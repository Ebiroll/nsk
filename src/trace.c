/*
 * trace.c: the event trace (include/nsktrace.h). A ring of records for
 * each CPU; every writer holds the kernel lock, so the rings need no
 * locking of their own and the records of all CPUs are in one order.
 *
 * Compiled only with TRACE=1. With TRACE=0 the hooks in the kernel are
 * empty macros and the kernel call answers -ENOSYS.
 */
#include "kernel.h"

#ifdef NSK_TRACE

#ifndef TRACE_ENTRIES
#define TRACE_ENTRIES 65536             /* each CPU, a power of two; 32 bytes each: 2 MiB */
#endif

int trace_on;                           /* the hooks look at this only */
static struct trace_record ring[MAX_CPUS][TRACE_ENTRIES];
static uint64_t logged[MAX_CPUS];
static uint64_t mask;
static unsigned state;
static unsigned trigger_event, trigger_value, trigger_after, trigger_least, trigger_cpu, countdown;
static uint64_t trigger_time;

/* Following a process: only what its threads do is recorded, what the
 * processes it starts do, and (NSK_FOLLOW_SERVERS) what a server thread does
 * from receiving a message of theirs to replying to it. A server that is
 * always busy would fill the rings with what it does for others. */
static uint64_t follow_end;
static unsigned follow_flags, follow_root, follow_parent, nfollow;
static uint32_t follow[MAX_PROCS];

/* The names of the threads that ran, kept past their end: a trace is
 * mostly read after the program has gone. */
static struct nsk_trace_name names[NSK_TRACE_NAMES];

static uint32_t serving[32];            /* a bit for a thread: it has a followed client's message */

static int serves(uint32_t tid)
{
    return serving[tid / 32 % 32] >> tid % 32 & 1;
}

static int followed(uint32_t pid)
{
    for (unsigned i = 0; i < nfollow; i++)
        if (follow[i] == pid)
            return 1;
    return 0;
}

static void follow_add(uint32_t pid)
{
    if (pid && !followed(pid) && nfollow < MAX_PROCS)
        follow[nfollow++] = pid;
}

static void freeze(void)
{
    state = NSK_TRACE_FROZEN;
    trace_on = 0;
}

/* A process has been made, by `parent` (0: the kernel). */
void trace_proc_start(uint32_t parent, uint32_t pid)
{
    if (!(follow_flags & NSK_FOLLOW_ON))
        return;
    if (follow_parent && parent == follow_parent) {     /* the one "trace run" waits for */
        follow_parent = 0;
        follow_root = pid;
        follow_add(pid);
    } else if (parent && followed(parent)) {
        follow_add(pid);
    }
}

void trace_proc_end(uint32_t pid)
{
    if (!(follow_flags & NSK_FOLLOW_ON))
        return;
    for (unsigned i = 0; i < nfollow; i++)
        if (follow[i] == pid)
            follow[i] = follow[--nfollow];              /* the number may be used again */
    if (pid == follow_root && state != NSK_TRACE_OFF) {
        follow_end = timer_count();
        freeze();
    }
}

void trace_log(unsigned event, const struct thread *t, uint32_t a, uint32_t b, uint32_t c)
{
    if (!(mask >> event & 1))
        return;
    const unsigned cpu = cpu_id();
    const uint32_t pid = t && t->proc ? (uint32_t)t->proc->pid : 0;
    int done_serving = 0, starts_serving = 0;
    static uint8_t lock_recorded[MAX_CPUS];
    if (follow_flags & NSK_FOLLOW_ON) {
        const uint32_t tid = t ? (uint32_t)t->tid : 0;
        int keep = followed(pid) || serves(tid);
        if (!keep && event == TRACE_THREAD_RUNNING && (followed(b) || serves(a))) {
            keep = 1;                                   /* it takes the CPU from one we follow: */
            c = NSK_TRACE_UNSEEN;                       /* that is all we say of it */
        } else if (event == TRACE_MSG_RECEIVE && (follow_flags & NSK_FOLLOW_SERVERS) && tid &&
                   (followed(b) || serves(a))) {
            starts_serving = !serves(tid) && !followed(pid) && t->state == STATE_RUNNING;
            serving[tid / 32 % 32] |= 1u << tid % 32;   /* a server with a message of ours: seen until it replies */
            keep = 1;
        } else if (keep && event == TRACE_MSG_REPLY && !followed(pid) && (followed(b) || serves(a))) {
            done_serving = 1;
        } else if (!keep && (event == TRACE_IRQ_ENTER || event == TRACE_IRQ_EXIT) && a >= 32) {
            keep = 1;                                   /* a device's interrupt, wherever it came: the */
            c = NSK_TRACE_UNSEEN;                       /* hardware may well work for the program */
        }
        /* The kernel's own time: only the entries of the processes followed
         * (a driver that polls its hardware makes thousands of calls while
         * it has our message), and for each of those where it ends, whoever
         * runs on from there. */
        if (event == TRACE_KERNEL_UNLOCK) {
            if (!lock_recorded[cpu])
                return;
            lock_recorded[cpu] = 0;
            if (!keep)
                c = NSK_TRACE_UNSEEN;
        } else if (event == TRACE_KERNEL_LOCK) {
            if (!followed(pid))
                return;
            lock_recorded[cpu] = 1;
        } else if (!keep) {
            return;
        }
    } else {
        lock_recorded[cpu] = 0;
    }
    if (starts_serving) {                               /* it was running already: say so, nothing else does */
        struct trace_record *out = &ring[cpu][logged[cpu]++ & (TRACE_ENTRIES - 1)];
        out->time = timer_count();
        out->event = TRACE_THREAD_RUNNING;
        out->cpu = (uint8_t)cpu;
        out->prio = t->prio;
        out->pid = pid, out->tid = (uint32_t)t->tid;
        out->a = out->b = out->c = 0;
    }
    struct trace_record *r = &ring[cpu][logged[cpu]++ & (TRACE_ENTRIES - 1)];
    r->time = timer_count();
    r->event = (uint16_t)event;
    r->cpu = (uint8_t)cpu;
    r->prio = t ? t->prio : 0;
    r->pid = pid;
    r->tid = t ? (uint32_t)t->tid : 0;
    r->a = a, r->b = b, r->c = c;
    if (event == TRACE_THREAD_RUNNING && t) {
        struct nsk_trace_name *n = &names[(unsigned)t->tid % NSK_TRACE_NAMES];
        if (n->tid != (uint32_t)t->tid || n->pid != pid) {
            n->tid = (uint32_t)t->tid, n->pid = pid;
            memcpy(n->name, t->name, sizeof(n->name) < sizeof(t->name) ? sizeof(n->name) : sizeof(t->name));
            n->name[sizeof(n->name) - 1] = 0;
        }
    }
    if (done_serving) {                                 /* out of sight from here on */
        struct trace_record *out = &ring[cpu][logged[cpu]++ & (TRACE_ENTRIES - 1)];
        *out = *r;
        out->event = TRACE_THREAD_BLOCKED;
        out->a = NSK_TRACE_UNSEEN, out->b = out->c = 0;
        serving[r->tid / 32 % 32] &= ~(1u << r->tid % 32);
    }
    if ((follow_flags & NSK_FOLLOW_HEAD) && logged[cpu] >= TRACE_ENTRIES - 2) {
        freeze();                                       /* a ring is full: keep the beginning */
        return;
    }

    if (state == NSK_TRACE_TRIGGERED) {
        if (!countdown || !--countdown) {
            state = NSK_TRACE_FROZEN;
            trace_on = 0;
        }
    } else if (event == TRACE_USER_STRING && !(a & NSK_TRACE_STRING_LAST)) {
        /* a trigger on "user" waits for the last part of a text: the text is then complete */
    } else if (trigger_event == (event == TRACE_USER_STRING ? TRACE_USER : event) + 1 && !trigger_time &&
               (trigger_value == 0xffffffffu ||
                (event == TRACE_USER_STRING ? NSK_TRACE_USER_CODE(a) == trigger_value
                                            : trigger_least ? a >= trigger_value : a == trigger_value))) {
        trigger_time = r->time;
        trigger_cpu = cpu;
        countdown = trigger_after;
        state = NSK_TRACE_TRIGGERED;
        if (!countdown) {
            state = NSK_TRACE_FROZEN;
            trace_on = 0;
        }
    }
}

long k_trace(struct thread *caller, long op, long a, long b, long c)
{
    switch (op) {
    case NSK_TRACE_STATUS: {
        struct nsk_trace_status s;
        memset(&s, 0, sizeof(s));
        s.version = 1;
        s.cpus = MAX_CPUS;
        s.entries = TRACE_ENTRIES;
        s.state = state;
        s.mask = mask;
        s.freq = timer_freq();
        s.now = timer_count();
        for (int i = 0; i < MAX_CPUS && i < 8; i++)
            s.logged[i] = logged[i];
        s.trigger_event = trigger_event;
        s.trigger_value = trigger_value;
        s.trigger_after = trigger_after;
        s.trigger_cpu = trigger_cpu;
        s.trigger_time = trigger_time;
        s.follow_flags = follow_flags;
        s.follow_root = follow_root;
        s.follow_end = follow_end;
        for (unsigned i = 0; i < nfollow && i < 16; i++)
            s.follow_pids[i] = follow[i];
        return xcopy(caller, (void *)a, 0, &s, sizeof(s));
    }
    case NSK_TRACE_START:
        trace_on = 0;
        memset(logged, 0, sizeof(logged));
        memset(names, 0, sizeof(names));
        mask = a ? (uint64_t)a : ~0UL;
        trigger_event = 0;
        trigger_time = 0;
        follow_flags = follow_root = follow_parent = nfollow = 0;
        memset(serving, 0, sizeof(serving));
        follow_end = 0;
        if (b & NSK_FOLLOW_ON) {                        /* b: flags, c: the process, or 0: the next one the caller starts */
            follow_flags = (unsigned)b;
            if (c)
                follow_root = (unsigned)c, follow_add((uint32_t)c);
            else if (caller->proc)
                follow_parent = (unsigned)caller->proc->pid;
        }
        state = NSK_TRACE_RUNNING;
        trace_on = 1;
        return 0;
    case NSK_TRACE_STOP:
        trace_on = 0;
        if (state != NSK_TRACE_FROZEN)
            state = NSK_TRACE_OFF;
        return 0;
    case NSK_TRACE_READ: {
        if (a < 0 || a >= MAX_CPUS || c < 0)
            return -EINVAL;
        uint64_t have = logged[a] < TRACE_ENTRIES ? logged[a] : TRACE_ENTRIES;
        uint64_t n = (uint64_t)c < have ? (uint64_t)c : have;
        uint64_t first = (logged[a] - n) & (TRACE_ENTRIES - 1);
        uint64_t run = n < TRACE_ENTRIES - first ? n : TRACE_ENTRIES - first;      /* up to the end of the ring */
        struct trace_record *out = (struct trace_record *)b;
        if (!user_ok(caller, out, n * sizeof(*out), 1))
            return -EFAULT;
        const int was = trace_on;               /* copying takes kernel calls of its own out of the picture */
        trace_on = 0;
        int bad = xcopy(caller, out, 0, &ring[a][first], run * sizeof(*out));
        if (!bad && n > run)
            bad = xcopy(caller, out + run, 0, &ring[a][0], (n - run) * sizeof(*out));
        trace_on = was;
        return bad ? -EFAULT : (long)n;
    }
    case NSK_TRACE_TRIGGER:
        if ((a & 0xff) >= TRACE_NEVENTS || state != NSK_TRACE_RUNNING)
            return -EINVAL;
        trigger_least = (a & NSK_TRACE_AT_LEAST) != 0;
        trigger_value = (unsigned)b;
        trigger_after = (unsigned)c;
        trigger_time = 0;
        trigger_event = (unsigned)(a & 0xff) + 1;
        return 0;
    case NSK_TRACE_GET_NAMES:
        return xcopy(caller, (void *)a, 0, names, sizeof(names));
    case NSK_TRACE_USER_EVENT:
        if (trace_on)
            trace_log(TRACE_USER, caller, (uint32_t)a & 0xffff, (uint32_t)b, (uint32_t)c);
        return 0;
    case NSK_TRACE_USER_STRING: {               /* 8 bytes a record; under the kernel lock, so one after another */
        if (!trace_on)
            return 0;
        char text[NSK_TRACE_STRING_MAX] = { 0 };
        size_t n = c < 0 ? 0 : (size_t)c < sizeof(text) ? (size_t)c : sizeof(text);
        if (n && xcopy(0, text, caller, (const void *)b, n))
            return -EFAULT;
        const unsigned parts = n ? (unsigned)(n + 7) / 8 : 1;
        for (unsigned i = 0; i < parts && trace_on; i++) {
            uint32_t w[2];
            memcpy(w, text + 8 * i, 8);
            trace_log(TRACE_USER_STRING, caller,
                      ((uint32_t)a & 0xffff) | i << 16 | (i == parts - 1 ? NSK_TRACE_STRING_LAST : 0), w[0], w[1]);
        }
        return 0;
    }
    }
    return -EINVAL;
}

#else

long k_trace(struct thread *caller, long op, long a, long b, long c)
{
    (void)caller, (void)op, (void)a, (void)b, (void)c;
    return -ENOSYS;
}

#endif
