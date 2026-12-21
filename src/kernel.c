/*
 * NSK microkernel core: threads, priority scheduler, synchronous message
 * passing, pulses, interrupt events, and the kernel-call dispatcher.
 *
 * Scheduling follows QNX Neutrino rules:
 *  - 256 priorities, the highest ready thread always runs (priority 0 = idle)
 *  - a thread made ready goes to the tail of its priority's queue
 *  - a preempted thread goes back to the head of its queue
 *  - SCHED_RR threads go to the tail after RR_TICKS ticks; SCHED_FIFO never
 *  - a server runs at the priority of the message (or pulse) it received
 *
 * Threads are either kernel threads (EL1t, in the kernel's address space,
 * stack in the kernel heap with a guard page below it) or the thread of a
 * process (EL0, in that process's lower-half address space). Exceptions run
 * on a per-CPU EL1h stack with interrupts masked and a shared ticket lock.
 * An outgoing FP thread saves its live registers before it can migrate.
 */
#include "kernel.h"
#include "nskinfo.h"
#ifdef NSK_RV32
#include "s31_trace.h"
#endif

#define current (this_cpu()->running)
static unsigned next_ticket, serving;

void kernel_lock(void)
{
    unsigned ticket = __atomic_fetch_add(&next_ticket, 1, __ATOMIC_RELAXED);
    while (__atomic_load_n(&serving, __ATOMIC_ACQUIRE) != ticket)
#ifdef NSK_RV32
        __asm__ volatile("nop");
#else
        __asm__ volatile("wfe");
#endif
}

void kernel_unlock(void)
{
    __atomic_store_n(&serving, __atomic_load_n(&serving, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE);
#ifndef NSK_RV32
    __asm__ volatile("dsb ish; sev" ::: "memory");
#endif
}

volatile uint64_t ticks;

static struct thread threads[MAX_THREADS];
static struct thread *rq_head[NPRIO], *rq_tail[NPRIO];
static uint64_t rq_bits[NPRIO / 64];
static struct thread *sleep_list;
static volatile int64_t realtime_offset;    /* real-time clock = time since boot + this */
static int timeouts_active;                 /* threads blocked with a TimerTimeout running */
static struct channel channels[MAX_CHANNELS];
static int connects[MAX_CONNECTS];          /* coid -> chid, 0 = free */
static struct process *conn_owner[MAX_CONNECTS];    /* who attached it; NULL: a kernel thread */
static struct sigevent irq_events[MAX_IRQS];
/* An interrupt whose pulse found the channel's queue full: the line is
 * masked and only its driver unmasks it, so a pulse that was dropped would
 * leave it dead for good. tick() sends it again until it goes in. */
static uint8_t irq_unsent[MAX_IRQS];
static int irq_unsent_n;
static struct process *irq_owner[MAX_IRQS];
static void release_process(struct process *p);
static void timers_release(struct process *p);
static void timers_tick(void);
static void timeout_after_call(struct thread *t);
static struct { char path[NAME_LEN]; int chid; } names[MAX_NAMES];      /* path manager */

static uint64_t fp_switches, ctx_switches;

extern char __tdata_start[], __tdata_end[], __tbss_start[], __tbss_end[];

#define ALIGN16(x) (((x) + 15) & ~(size_t)15)

static const char *const state_names[] = {
    "DEAD", "RUNNING", "READY", "SEND", "REPLY", "RECEIVE", "NANOSLEEP", "JOIN", "ZOMBIE", "MUTEX", "CONDVAR", "SEM", "STOPPED",
};

/* ---------------------------------------------------------------- ready queue */

static void rq_insert(struct thread *t, int at_head)
{
    int p = t->prio;
    t->rq_next = t->rq_prev = 0;
    if (!rq_head[p]) {
        rq_head[p] = rq_tail[p] = t;
    } else if (at_head) {
        t->rq_next = rq_head[p];
        rq_head[p]->rq_prev = t;
        rq_head[p] = t;
    } else {
        t->rq_prev = rq_tail[p];
        rq_tail[p]->rq_next = t;
        rq_tail[p] = t;
    }
    rq_bits[p / 64] |= 1ULL << (p % 64);
}

static void rq_remove(struct thread *t)
{
    int p = t->prio;
    if (t->rq_prev) t->rq_prev->rq_next = t->rq_next; else rq_head[p] = t->rq_next;
    if (t->rq_next) t->rq_next->rq_prev = t->rq_prev; else rq_tail[p] = t->rq_prev;
    t->rq_next = t->rq_prev = 0;
    if (!rq_head[p])
        rq_bits[p / 64] &= ~(1ULL << (p % 64));
}

static struct thread *rq_best(unsigned cpu)
{
    for (int i = NPRIO / 64 - 1; i >= 0; i--) {
        uint64_t bits = rq_bits[i];
        while (bits) {
            int bit = 63 - __builtin_clzll(bits);
            for (struct thread *t = rq_head[i * 64 + bit]; t; t = t->rq_next)
                if (t->runmask & (1u << cpu))
                    return t;
            bits &= ~(1ULL << bit);
        }
    }
    return 0;
}

/* Once this CPU has chosen its thread, kick peers which can improve on
 * their current priority. GIC target bits come from each banked interface. */
static void notify_peers(void)
{
    unsigned targets = 0;
    for (unsigned i = 0; i < MAX_CPUS; i++) {
        struct thread *r = cpus[i].running;
        if (i == cpu_id() || !r) continue;
        struct thread *best = rq_best(i);
        if (best && best->prio > r->prio)
            targets |= cpus[i].gic_target;
    }
    if (targets) gic_resched(targets);
}

/* A debugger holds its process, or lets only another thread of it run. */
static int held(struct thread *t)
{
    return t->proc && t->proc->stopped && t->proc->only != t->tid;
}

static void make_ready(struct thread *t)
{
    if (t->tmo_active) {                        /* it got what it waited for: the timeout is off */
        t->tmo_active = 0;
        timeouts_active--;
    }
    if (held(t)) {
        t->state = STATE_STOPPED;
        return;
    }
    t->state = STATE_READY;
    rq_insert(t, 0);
    TRACE(TRACE_THREAD_READY, t, current ? current->tid : 0, 0, 0);
}

static void unlink_from(struct thread **head, struct thread *t)
{
    for (; *head; head = &(*head)->wnext)
        if (*head == t) { *head = t->wnext; return; }
}

/* Queue by priority, FIFO within a priority. */
static void insert_by_prio(struct thread **head, struct thread *t)
{
    while (*head && (*head)->prio >= t->prio)
        head = &(*head)->wnext;
    t->wnext = *head;
    *head = t;
}

static struct thread *sync_list;         /* threads waiting on sync objects, by priority */

static void set_prio(struct thread *t, int prio)
{
    if (t->prio == prio)
        return;
    TRACE(TRACE_PRIORITY_CHANGE, t, t->prio, prio, 0);
    struct thread **queue = 0;                  /* a wait queue kept sorted by priority */
    if (t->state == STATE_MUTEX || t->state == STATE_CONDVAR || t->state == STATE_SEM)
        queue = &sync_list;
    else if (t->state == STATE_SEND && t->chan)
        queue = &t->chan->send_q;
    if (t->state == STATE_READY) {
        rq_remove(t);
        t->prio = (uint8_t)prio;
        rq_insert(t, 0);
    } else if (queue) {
        unlink_from(queue, t);
        t->prio = (uint8_t)prio;
        insert_by_prio(queue, t);
    } else {
        t->prio = (uint8_t)prio;
    }
}

/* Effective priority: the thread's running priority, raised to that of the
 * highest thread waiting for a mutex it holds (priority inheritance). */
static void update_prio(struct thread *t)
{
    int p = t->run_prio;
    for (struct thread *w = sync_list; w; w = w->wnext)
        if (w->state == STATE_MUTEX && w->sync_owner == t && w->prio > p)
            p = w->prio;
    set_prio(t, p);
}

/* Direct hand-off, QNX's fast path for messages. A thread that a message
 * has just made runnable (the server a client sent to, the client a server
 * replied to) is not put on the ready queue: this CPU runs it next, with
 * what is left of the time slice of the thread that woke it. The data it
 * needs is in this CPU's cache, no other CPU has to be woken, and nobody
 * of the same priority gets in between. A thread that may not run on this
 * CPU, or whose process is stopped, goes the ordinary way. */
static void hand_off(struct thread *t)
{
    struct cpu *cpu = this_cpu();
    if (cpu->handoff || !(t->runmask & (1u << cpu_id())) || held(t)) {
        make_ready(t);
        return;
    }
    TRACE(TRACE_THREAD_READY, t, current->tid, 1, 0);
    t->state = STATE_READY;                     /* ready, but held here, not in the queue */
    t->slice = current->slice;
    cpu->handoff = t;
}

/* Pick who runs next. Called on the way out of every exception. */
static void reschedule(void)
{
    struct thread *c = current;
    struct thread *n = rq_best(cpu_id());
    struct cpu *cpu = this_cpu();
    struct thread *h = cpu->handoff;

    cpu->handoff = 0;
    cpu->quiet = 0;
    if (h) {
        /* It runs now unless something more urgent is waiting, or the
         * thread that woke it is still running and outranks it. */
        int beaten = (n && n->prio > h->prio) ||
                     (c && c->state == STATE_RUNNING && c->prio > h->prio);
        if (h->state != STATE_READY) {
            h = 0;                              /* killed or stopped in the meantime */
        } else if (beaten) {
            rq_insert(h, 1);                    /* the ordinary way, at the head */
            n = rq_best(cpu_id());
            h = 0;
        } else {
            if (c && c->state == STATE_RUNNING) {   /* a reply: the server steps aside */
                TRACE(TRACE_THREAD_READY, c, h->tid, 2, 0);
                c->state = STATE_READY;
                rq_insert(c, 1);
                c->yield = 0;
            }
            h->state = STATE_RUNNING;
            h->cpu = (uint8_t)cpu_id();
            if (h->slice <= 0)
                h->slice = RR_TICKS;
            current = h;
            cpu->quiet = 1;
            return;
        }
    }

    if (c && c->state == STATE_RUNNING) {
        if ((c->runmask & (1u << cpu_id())) &&
            (!n || n->prio < c->prio || (n->prio == c->prio && !c->yield))) {
            c->yield = 0;                       /* nobody to yield to */
            if (c->slice <= 0)
                c->slice = RR_TICKS;
            return;                             /* keep running */
        }
        TRACE(TRACE_THREAD_READY, c, 0, 2, 0);
        c->state = STATE_READY;
        rq_insert(c, !c->yield);                /* preempted: head; yielded: tail */
        c->yield = 0;
        n = rq_best(cpu_id());
    }
    /* There is a pinned idle thread for each online CPU. */
    rq_remove(n);
    n->state = STATE_RUNNING;
    n->cpu = (uint8_t)cpu_id();
    if (n->slice <= 0)
        n->slice = RR_TICKS;
    current = n;
}

/* ---------------------------------------------------------------- per-thread CPU state */

#ifdef NSK_RV32
static void arch_switch(struct thread *old)
{
    if (old == current)
        return;
    ctx_switches++;
    if (old && old->fp)
        rv_fp_save(old->fp);
    if (current->fp)
        rv_fp_restore(current->fp);
    else
        rv_fp_off();
    if (current->proc)
        __asm__ volatile(".4byte 0x0000100f" ::: "memory");     /* fence.i: new code, breakpoints */
}

#else
static void set_fp(int on)
{
    uint64_t v = on ? (3UL << 20) : 0;
    __asm__ volatile("msr cpacr_el1, %0; isb" :: "r"(v));
}

/* The caller owns this CPU's register file until it releases the lock, or
 * acknowledges an explicit request to quiesce the current process. */
static void save_registers(struct thread *t)
{
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(t->tpidr));
    if (this_cpu()->fp_loaded)
        fp_save(t->fp);
}

static void arch_switch(struct thread *old)
{
    struct thread *n = current;
    if (old != n) {
        if (old && old->state != STATE_DEAD && old->state != STATE_ZOMBIE)
            save_registers(old);
        __asm__ volatile("msr tpidr_el0, %0" :: "r"(n->tpidr));
        mmu_user_switch(n->proc);
        ctx_switches++;
    }
    int fp = n->fp != 0;
    if (this_cpu()->fp_loaded != fp || !old)
        set_fp(fp);
    if (fp && (old != n || !this_cpu()->fp_loaded)) {
        fp_restore(n->fp);
        fp_switches++;
    }
    this_cpu()->fp_loaded = fp;
}

#endif
/* Stop a remote thread before accessing its saved frame or recycling its
 * process. The target services the request even while waiting for our lock. */
static void quiesce_process(struct process *p)
{
    for (unsigned i = 0; i < MAX_CPUS; i++) {
        struct cpu *cpu = &cpus[i];
        if (i == cpu_id() || !cpu->running || cpu->running->proc != p)
            continue;
        __atomic_store_n(&cpu->quiesce, 1, __ATOMIC_RELEASE);
#ifndef NSK_RV32
        __asm__ volatile("dsb ish; sev" ::: "memory");
#endif
        gic_resched(cpu->gic_target);
        while (__atomic_load_n(&cpu->quiesce, __ATOMIC_ACQUIRE))
#ifdef NSK_RV32
            __asm__ volatile("nop");
#else
            __asm__ volatile("wfe");
#endif
        struct thread *t = cpu->running;
        cpu->running = 0;
        make_ready(t);                   /* its frame is now usable on any CPU */
    }
}

/* ---------------------------------------------------------------- threads */

static void thread_trampoline_exit(void *status)
{
    ThreadDestroy(0, -1, status);
}

static void set_name(struct thread *t, const char *name)
{
    size_t i = 0;
    for (; name && name[i] && i < THREAD_NAME_LEN - 1; i++)
        t->name[i] = name[i];
    t->name[i] = 0;
}

#ifdef NSK_RV32
/* The thread of a program, or with p NULL of the kernel. */
int rv_thread_create(struct process *p, void *(*fn)(void *), void *arg, const void *attr,
                     int def_prio, int def_policy, const char *name)
#else
int kthread_create(void *(*fn)(void *), void *arg, const struct _thread_attr *at,
                   int def_prio, int def_policy, const char *name)
#endif
{
#ifdef NSK_RV32
    const struct _thread_attr *at = attr;
    const char *tdata = p ? (char *)(uintptr_t)p->tls_vaddr : __tdata_start;
    size_t tdata_size = p ? p->tls_filesz : (size_t)(__tdata_end - __tdata_start);
    size_t tls_image = p ? p->tls_memsz : (size_t)(__tbss_end - __tdata_start);
#else
    const char *tdata = __tdata_start;
    size_t tdata_size = (size_t)(__tdata_end - __tdata_start);
    size_t tls_image = (size_t)(__tbss_end - __tdata_start);
#endif
    int prio = at && at->__param.sched_priority ? at->__param.sched_priority : def_prio;
    int policy = at && at->__policy ? at->__policy : def_policy;
    size_t ssize = at && at->__stacksize ? at->__stacksize : DEFAULT_STACK;
    uint8_t *base = at ? at->__stackaddr : 0;
    int flags = at ? at->__flags : 0;
#ifdef NSK_RV32
    if (p && p->fpu)
        flags |= NSK_THREAD_FPU;
    if (!fn || ssize > UINTPTR_MAX - (uintptr_t)base || (!base && ssize > kheap_size()))
        return -EINVAL;
#endif

    if (prio < 0 || prio >= NPRIO || (policy != SCHED_FIFO && policy != SCHED_RR))
        return -EINVAL;
    ssize &= ~(size_t)15;
    if (ssize < MIN_STACK || ((uintptr_t)base & 15))
        return -EINVAL;
    /* the TLS and TCB must leave room for STACK_MAGIC (and the stack check in leave()) */
    size_t tls_size = ALIGN16(sizeof(struct _thread_local_storage)) + ALIGN16(16 + tls_image);
    if (tls_size >= ssize - 16)
        return -EINVAL;

    struct thread *t = 0;
    for (int i = 0; i < MAX_THREADS && !t; i++)
        if (threads[i].state == STATE_DEAD)
            t = &threads[i];
    if (!t)
        return -EAGAIN;
    int tid = (int)(t - threads) + 1;

    int owned = !base;
    uint8_t *raw = 0, *guard = 0;
    if (owned) {
#ifdef NSK_RV32
        base = raw = p ? kmalloc_psram(ssize) : kmalloc(ssize);
        if (!base)
            return -ENOMEM;
#else
        /* page-aligned stack with an unmapped guard page below it */
        if (!(raw = kmalloc(ssize + 2 * PAGE_SIZE)))
            return -ENOMEM;
        guard = (uint8_t *)(((uintptr_t)raw + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1));
        base = guard + PAGE_SIZE;
#endif
    }
    struct fpctx *fp = 0;
    if (flags & NSK_THREAD_FPU) {
        if (!(fp = kmalloc(sizeof(*fp)))) {
            kfree(raw);
            return -ENOMEM;
        }
        memset(fp, 0, sizeof(*fp));
    }

    /* Top of the stack, downwards:
     *   struct _thread_local_storage
     *   __thread variables (.tdata copy, .tbss zeroed)
     *   16-byte TCB  <- TPIDR_EL0, and the initial stack pointer
     */
    uint8_t *top = base + ssize;
    struct _thread_local_storage *tls =
        (struct _thread_local_storage *)(top - ALIGN16(sizeof(*tls)));
    uint8_t *tp = (uint8_t *)tls - ALIGN16(16 + tls_image);
    memset(tp, 0, (size_t)(top - tp));
    memcpy(tp + 16, tdata, tdata_size);
    ((void **)tp)[0] = tls;
    tls->__exitfunc = at ? at->__exitfunc : 0;
    tls->__arg = arg;
    tls->__errptr = &tls->__errval;
#ifdef NSK_RV32
    tls->__pid = p ? p->pid : 1;
#else
    tls->__pid = 1;
#endif
    tls->__tid = tid;
    tls->__stackaddr = base;
    *(uint64_t *)base = STACK_MAGIC;
#ifndef NSK_RV32
    if (guard)
        mmu_guard(guard, 1);

#endif
    memset(t, 0, sizeof(*t));
    struct frame *f = &t->frame;
    f->x[0] = (uint64_t)arg;
    /* returning from fn lands here with the return value in x0 */
    f->x[30] = (uint64_t)(tls->__exitfunc ? tls->__exitfunc : thread_trampoline_exit);
    f->sp_el0 = (uint64_t)tp;                   /* the thread's own stack */
    f->elr = (uint64_t)fn;
#ifdef NSK_RV32
    f->x[28] = (uintptr_t)(tp + 16);    /* RISC-V tp addresses the TLS image */
#else
    f->spsr = 0x4;                              /* EL1t: EL1 on SP_EL0, interrupts enabled */

#endif
    t->ctx = f;
    t->tid = tid;
    t->prio = t->base_prio = t->run_prio = (uint8_t)prio;
    t->policy = (uint8_t)policy;
    t->stack_base = base;
    t->stack_size = ssize;
    t->stack_owned = owned;
#ifdef NSK_RV32
    t->detached = !!(flags & PTHREAD_CREATE_DETACHED);
    t->ustack_size = ssize;
    if ((t->proc = p))
        p->nthreads++;
#endif
    t->stack_raw = raw;
    t->guard = guard;
    t->tpidr = (uint64_t)tp;
    t->fp = fp;
    t->runmask = current ? current->runmask : online_cpus;
#ifdef NSK_RV32
    if (p && (!current || current->proc != p))
        t->runmask = online_cpus;               /* the first thread of a program */
#endif
    set_name(t, name ? name : "thread");
    make_ready(t);
    return tid;
}

#ifdef NSK_RV32
int kthread_create(void *(*fn)(void *), void *arg, const struct _thread_attr *at,
                   int def_prio, int def_policy, const char *name)
{
    return rv_thread_create(current ? current->proc : 0, fn, arg, at, def_prio, def_policy, name);
}
#endif

#ifndef NSK_RV32
/* A thread at EL0 in process p. Its stack and TLS live in the process and
 * are set up by proc_thread_create(). */
int uthread_create(struct process *p, const struct uthread_args *a)
{
    struct thread *t = 0;
    for (int i = 0; i < MAX_THREADS && !t; i++)
        if (threads[i].state == STATE_DEAD)
            t = &threads[i];
    if (!t)
        return -EAGAIN;
    struct fpctx *fp = 0;
    if (a->fpu) {
        if (!(fp = kmalloc(sizeof(*fp))))
            return -ENOMEM;
        memset(fp, 0, sizeof(*fp));
    }
    memset(t, 0, sizeof(*t));
    t->fp = fp;
    t->frame.x[0] = (uint64_t)a->arg0;
    t->frame.x[1] = (uint64_t)a->arg1;
    t->frame.x[30] = a->lr;                     /* where the thread function returns to */
    t->frame.sp_el0 = a->sp;
    t->frame.elr = a->entry;
    t->frame.spsr = 0x0;                        /* EL0t, interrupts enabled */
    t->ctx = &t->frame;
    t->tid = (int)(t - threads) + 1;
    t->prio = t->base_prio = t->run_prio = (uint8_t)a->prio;
    t->policy = (uint8_t)a->policy;
    t->proc = p;
    t->tpidr = a->tp;
    t->ustack = a->stack;
    t->ustack_size = a->stack_size;
    t->uslot = a->slot;
    t->detached = a->detached;
    t->runmask = current && current->proc == p ? current->runmask : online_cpus;
    set_name(t, a->name);
    p->nthreads++;
    make_ready(t);
    return t->tid;
}

#endif
static struct thread *thread_by_id(long tid)
{
    if (tid < 1 || tid > MAX_THREADS || threads[tid - 1].state == STATE_DEAD)
        return 0;
    return &threads[tid - 1];
}

static void debug_pulse(int coid, int code, int pid);

static void thread_kill(struct thread *t)
{
    /* TODO: clients REPLY-blocked on a dying server stay blocked. */
    if (t->tmo_active) {
        t->tmo_active = 0;
        timeouts_active--;
    }
    t->tmo_flags = 0;
    if (t->state == STATE_READY)
        rq_remove(t);
    if (t->state == STATE_NANOSLEEP)
        unlink_from(&sleep_list, t);
    if ((t->state == STATE_SEND || t->state == STATE_RECEIVE) && t->chan) {
        unlink_from(&t->chan->send_q, t);
        unlink_from(&t->chan->recv_q, t);
    }
    if (t->state == STATE_JOIN && t->join_target)
        unlink_from(&t->join_target->joiners, t);
    if (t->state == STATE_MUTEX || t->state == STATE_CONDVAR || t->state == STATE_SEM) {
        struct thread *owner = t->state == STATE_MUTEX ? t->sync_owner : 0;
        unlink_from(&sync_list, t);
        t->state = STATE_DEAD;
        if (owner)
            update_prio(owner);                 /* it no longer inherits from us */
    }
    t->state = STATE_DEAD;
    for (struct thread *w = sync_list; w; w = w->wnext)
        if (w->sync_owner == t)
            w->sync_owner = 0;                  /* a mutex whose owner died stays locked */

    int joined = t->joiners != 0;
    while (t->joiners) {                        /* wake everyone waiting in ThreadJoin */
        struct thread *j = t->joiners;
        t->joiners = j->wnext;
        if (j->join_status)
            xcopy(j, j->join_status, 0, &t->exit_status, sizeof(void *));
        j->join_target = 0;
        j->ctx->x[0] = 0;
        make_ready(j);
    }


    kfree(t->fp);
    t->fp = 0;
    if (t->proc) {                              /* frees the process with its last thread */
        struct process *p = t->proc;
        t->proc = 0;
#ifdef NSK_RV32
        if (p->only == t->tid && p->nthreads > 1) {     /* the thread being stepped has ended */
            p->only = p->stop_tid = 0;
            p->stop_signal = 5;
            debug_pulse(p->debugger, NSK_PULSE_STOPPED, p->pid);
        }
        if (p->nthreads == 1)
            debug_pulse(p->debugger, NSK_PULSE_EXITED, p->pid);
#endif
        if (!proc_thread_gone(p, t->ustack, t->ustack_size, t->uslot)) {
            release_process(p);                 /* process gone: channels, interrupts, ... */
        } else if (!joined && !t->detached) {
            t->state = STATE_ZOMBIE;            /* keep the exit status for ThreadJoin */
            t->zproc = p;
        }
    }
#ifdef NSK_RV32
    else if (!joined && !t->detached)
        t->state = STATE_ZOMBIE;
#endif
    if (t->stack_owned) {                       /* the kernel has its own stack, so */
#ifndef NSK_RV32
        mmu_guard(t->guard, 0);                 /* this is safe even for `current` */
#endif
        kfree(t->stack_raw);
    }
}

/* ---- debugging: stopping a process, and who is told ---------------------- */

#ifndef NSK_RV32
static int dumper_coid, dumper_pid;     /* told of faults in processes without a debugger */
#endif
static struct channel *chan_by_coid(long coid);
static long pulse_send(struct channel *ch, int prio, int code, int value);

static void debug_pulse(int coid, int code, int pid)
{
    struct channel *ch = coid ? chan_by_coid(coid) : 0;
    if (ch)
        pulse_send(ch, 15, code, pid);
}

static void proc_stop(struct process *p, int tid, int signal, uint64_t addr)
{
    quiesce_process(p);
    p->stopped = 1;
    p->only = 0;
    p->stop_tid = tid;
    p->stop_signal = signal;
    p->stop_addr = addr;
    for (int i = 0; i < MAX_THREADS; i++) {
        struct thread *t = &threads[i];
        if (t->proc != p)
            continue;
        if (t->state == STATE_READY)
            rq_remove(t);
        if (t->state == STATE_READY || t->state == STATE_RUNNING)
            t->state = STATE_STOPPED;           /* blocked threads stop when they wake */
    }
}

static void proc_resume(struct process *p)
{
    p->stopped = p->only = 0;
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].proc == p && threads[i].state == STATE_STOPPED)
            make_ready(&threads[i]);
}

/* End a whole process: what exit() and a fault in any of its threads do. */
static void kill_process(struct process *p)
{
    quiesce_process(p);
    if (p->debugger)
        debug_pulse(p->debugger, NSK_PULSE_EXITED, p->pid);
    p->debugger = 0;
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].state != STATE_DEAD && threads[i].proc == p)
            thread_kill(&threads[i]);
}

static long k_thread_join(long tid, void **status)
{
    struct thread *t = thread_by_id(tid);
    if (!t || (t->state == STATE_ZOMBIE ? t->zproc : t->proc) != current->proc)
        return -ESRCH;
    if (t == current)
        return -EDEADLK;
    if (status && !user_ok(current, status, sizeof(*status), 1))
        return -EFAULT;
#ifdef NSK_RV32
    if (t->detached)
        return -EINVAL;
#endif
    if (t->state == STATE_ZOMBIE) {             /* already ended: collect and free the slot */
        if (status)
            xcopy(current, status, 0, &t->exit_status, sizeof(void *));
        t->state = STATE_DEAD;
        return 0;
    }
    current->join_target = t;
    current->join_status = status;
    current->wnext = t->joiners;
    t->joiners = current;
    current->state = STATE_JOIN;
    return 0;
}

/* ThreadDetach: the thread will not be joined. One that has ended already
 * (a zombie, kept for its exit status) gives its slot back now. */
static long k_thread_detach(long tid)
{
    struct thread *t = tid ? thread_by_id(tid) : current;
    if (!t || (t->state == STATE_ZOMBIE ? t->zproc : t->proc) != current->proc)
        return -ESRCH;
    if (t->detached || t->joiners)
        return -EINVAL;                         /* detached before, or someone is joining it */
    if (t->state == STATE_ZOMBIE)
        t->state = STATE_DEAD;
    else
        t->detached = 1;
    return 0;
}

/* ---------------------------------------------------------------- time */

static void irq_resend(void);

static void tick(void)
{
    unsigned elapsed = 1;
#ifdef NSK_RV32
    /* Both comparators use unit 0. Account elapsed milliseconds once,
     * even if a pending level is sampled again or ticks coalesce. */
    timer_rearm();
    uint64_t now = timer_ticks();
    struct cpu *cpu = this_cpu();
    if (now == cpu->timer_compare)
        return;
    elapsed = (unsigned)(now - cpu->timer_compare);
    cpu->timer_compare = now;
    if (cpu_id() == 0)
        ticks = now;
#else
    ticks = timer_ticks();
    timer_rearm();
#endif
    if (irq_unsent_n)
        irq_resend();
    if (current) {
        current->cpu_ticks += elapsed;
        if (current->policy == SCHED_RR && (current->slice -= (int)elapsed) <= 0) {
            current->slice = 0;
            current->yield = 1;                 /* timeslice used: to the tail */
        }
    }
#ifdef NSK_RV32
    if (cpu_id() != 0)
        return;                         /* core 0 owns global deadlines */
#endif
    while (sleep_list && sleep_list->wake_tick <= ticks) {
        struct thread *t = sleep_list;
        sleep_list = t->wnext;
        t->ctx->x[0] = 0;
        make_ready(t);
    }
    timers_tick();
}

static long k_nanosleep(uint64_t ns)
{
    uint64_t t = (ns + 999999) / 1000000;       /* round up to ticks */
    if (t == 0) t = 1;
    /* Count from the tick we are in now, read from the counter: `ticks` is
     * only as fresh as the last tick interrupt, which may have been held up. */
    current->wake_tick = timer_ticks() + t;
    struct thread **pp = &sleep_list;
    while (*pp && (*pp)->wake_tick <= current->wake_tick)
        pp = &(*pp)->wnext;
    current->wnext = *pp;
    *pp = current;
    current->state = STATE_NANOSLEEP;
    return 0;
}

/* ---------------------------------------------------------------- messages */

static struct channel *chan_by_id(long chid)
{
    if (chid < 1 || chid > MAX_CHANNELS || !channels[chid - 1].used)
        return 0;
    return &channels[chid - 1];
}

static struct channel *chan_by_coid(long coid)
{
    if (coid < 1 || coid > MAX_CONNECTS || !connects[coid - 1])
        return 0;
    return chan_by_id(connects[coid - 1]);
}

static long k_channel_create(void)
{
    for (int i = 0; i < MAX_CHANNELS; i++)
        if (!channels[i].used) {
            memset(&channels[i], 0, sizeof(channels[i]));
            channels[i].used = 1;
            channels[i].owner = current->proc;
            return i + 1;
        }
    return -EAGAIN;
}

static long k_connect_attach(long chid)
{
    if (!chan_by_id(chid))
        return -ESRCH;
    for (int i = 0; i < MAX_CONNECTS; i++)
        if (!connects[i]) {
            connects[i] = (int)chid;
            conn_owner[i] = current->proc;
            return i + 1;
        }
    return -EAGAIN;
}

/* Take a channel away: everyone blocked on it gets -ESRCH, connections to
 * it close, and its name disappears. */
static void channel_destroy(struct channel *ch)
{
    int chid = (int)(ch - channels) + 1;
    for (struct thread *t = ch->send_q, *n; t; t = n) {     /* clients not yet received */
        n = t->wnext;
        t->ctx->x[0] = (uintptr_t)-ESRCH;
        make_ready(t);
    }
    for (struct thread *t = ch->recv_q, *n; t; t = n) {     /* servers waiting on it */
        n = t->wnext;
        t->ctx->x[0] = (uintptr_t)-ESRCH;
        make_ready(t);
    }
    for (int i = 0; i < MAX_THREADS; i++)                   /* clients waiting for a reply */
        if (threads[i].state == STATE_REPLY && threads[i].chan == ch) {
            threads[i].ctx->x[0] = (uintptr_t)-ESRCH;
            make_ready(&threads[i]);
        }
    for (int i = 0; i < MAX_CONNECTS; i++)
        if (connects[i] == chid)
            connects[i] = 0;
    for (int i = 0; i < MAX_NAMES; i++)
        if (names[i].chid == chid)
            names[i].chid = 0;
    ch->used = 0;
}

static long k_channel_destroy(long chid)
{
    struct channel *ch = chan_by_id(chid);
    if (!ch)
        return -ESRCH;
    if (ch->owner != current->proc)
        return -EPERM;
    channel_destroy(ch);
    return 0;
}

static long k_connect_detach(long coid)
{
    if (coid < 1 || coid > MAX_CONNECTS || !connects[coid - 1])
        return -ESRCH;
    if (conn_owner[coid - 1] != current->proc)
        return -EPERM;
    struct channel *ch = chan_by_id(connects[coid - 1]);
    connects[coid - 1] = 0;
    conn_owner[coid - 1] = 0;
    if (ch && ch->owner != current->proc)      /* the server drops what it kept for this connection */
        pulse_send(ch, 10, _PULSE_CODE_DISCONNECT, (int)coid);
    return 0;
}

/* ---- path manager: names for channels ----------------------------------------- */

static long k_path_attach(const char *upath, long chid)
{
    char path[NAME_LEN];
    struct channel *ch = chan_by_id(chid);
    int len = copy_in_str(current, path, upath, sizeof(path));
    if (len < 0)
        return -EFAULT;
    if (path[0] != '/' || len >= NAME_LEN - 1)
        return -EINVAL;
    if (!ch)
        return -ESRCH;
    if (ch->owner != current->proc)
        return -EPERM;
    int slot = -1;
    for (int i = 0; i < MAX_NAMES; i++) {
        if (names[i].chid && !strcmp(names[i].path, path))
            return -EEXIST;
        if (!names[i].chid && slot < 0)
            slot = i;
    }
    if (slot < 0)
        return -EAGAIN;
    memcpy(names[slot].path, path, (size_t)len + 1);
    names[slot].chid = (int)chid;
    return 0;
}

/* The server for a path is the one with the longest registered name that
 * is the path itself or a directory above it. "/" catches everything
 * else (the image filesystem). */
static long k_path_open(const char *upath)
{
    char path[NAME_LEN];
    int best = -1;
    size_t best_len = 0;
    if (copy_in_str(current, path, upath, sizeof(path)) < 0)
        return -EFAULT;
    for (int i = 0; i < MAX_NAMES; i++) {
        size_t n = strlen(names[i].path);
        if (!names[i].chid || strncmp(path, names[i].path, n))
            continue;
        if ((path[n] == 0 || path[n] == '/' || n == 1) && (best < 0 || n > best_len)) {
            best = i;
            best_len = n;
        }
    }
    return best < 0 ? -ENOENT : k_connect_attach(names[best].chid);
}

/* ---- a look inside, for ps ---------------------------------------------------- */

static struct thread *thread_of(struct process *p, int tid)
{
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].proc == p && threads[i].tid == tid && threads[i].state != STATE_DEAD &&
            threads[i].state != STATE_ZOMBIE)
            return &threads[i];
    return 0;
}

/* The debugging calls: see include/neutrino.h. */
static long k_debug(int op, int pid, long a, long b, long c)
{
    struct process *me = current->proc;
    struct process *p = pid ? proc_by_pid(pid) : 0;

#ifndef NSK_RV32
    if (op == NSK_DBG_ATTACH && !pid) {
        dumper_coid = (int)a;
        dumper_pid = me ? me->pid : 0;
        return 0;
    }
#endif
    if (!p || p == me)
        return -ESRCH;

    switch (op) {
    case NSK_DBG_ATTACH:
        p->debugger = (int)a;
        return 0;
    case NSK_DBG_STOP:
        if (!p->stopped || p->only) {
#ifdef NSK_RV32
            rv_debug_stopped();
#endif
            proc_stop(p, 0, 2, 0);
            debug_pulse(p->debugger, NSK_PULSE_STOPPED, p->pid);
        }
        return 0;
    case NSK_DBG_CONT: {
        struct thread *t = a ? thread_of(p, (int)a) : 0;
        if (a && !t)
            return -ESRCH;
#ifdef NSK_RV32
        if (t) {                                /* this one only. The debugger sets the breakpoints */
            p->only = t->tid;
            if (t->state == STATE_STOPPED)
                make_ready(t);
            return 0;
        }
#else
        if (t) {
            if (t->state == STATE_RUNNING) quiesce_process(p);
            t->step = 1;
            t->frame.spsr |= 1UL << 21;         /* PSTATE.SS: one instruction, then the exception */
        }
#endif
        proc_resume(p);
        return 0;
    }
    case NSK_DBG_STATUS: {
        struct nsk_dbg_status st;
        memset(&st, 0, sizeof(st));
        st.stopped = p->stopped && !p->only;
        st.tid = p->stop_tid;
        st.signal = p->stop_signal;
        st.nthreads = p->nthreads;
        st.addr = p->stop_addr;
        memcpy(st.name, p->name, sizeof(st.name) < sizeof(p->name) ? sizeof(st.name) : sizeof(p->name));
        return xcopy(current, (void *)a, 0, &st, sizeof(st));
    }
    case NSK_DBG_GETREGS:
    case NSK_DBG_SETREGS: {
        struct thread *t = thread_of(p, (int)a);
        struct nsk_dbg_regs r;
        if (!t)
            return -ESRCH;
        if (t->state == STATE_RUNNING) quiesce_process(p);
#ifdef NSK_RV32
        /* where the frame keeps x1..x31 */
        static const uint8_t at[32] = { 0, 30, 31, 27, 28, 8, 9, 10, 15, 16, 0, 1, 2, 3, 4, 5, 6, 7,
                                        17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 11, 12, 13, 14 };
        uint32_t *w = (uint32_t *)&t->frame;
        if (op == NSK_DBG_GETREGS) {
            r.x[0] = 0;
            for (int i = 1; i < 32; i++) r.x[i] = w[at[i]];
            r.pc = t->frame.elr;
            return xcopy(current, (void *)b, 0, &r, sizeof(r));
        }
        if (xcopy(0, &r, current, (const void *)b, sizeof(r)))
            return -EFAULT;
        for (int i = 1; i < 32; i++) w[at[i]] = r.x[i];
        t->frame.elr = r.pc;
        return 0;
    }
    case NSK_DBG_THREAD: {
        struct thread *t = thread_of(p, (int)a);
        if (!t)
            return -ESRCH;
        if (c <= 0 || !user_ok(current, (void *)b, (size_t)c, 1))
            return -EFAULT;
        return ksnprintf((char *)b, (size_t)c, "%s %s", t->name, state_names[t->state]);
    }
#else
        if (op == NSK_DBG_GETREGS) {
            memcpy(r.x, t->frame.x, sizeof(r.x));
            r.sp = t->frame.sp_el0;
            r.pc = t->frame.elr;
            r.pstate = t->frame.spsr;
            return xcopy(current, (void *)b, 0, &r, sizeof(r));
        }
        if (xcopy(0, &r, current, (const void *)b, sizeof(r)))
            return -EFAULT;
        memcpy(t->frame.x, r.x, sizeof(r.x));
        t->frame.sp_el0 = r.sp;
        t->frame.elr = r.pc;
        t->frame.spsr = (t->frame.spsr & ~0xf0000000UL) | (r.pstate & 0xf0000000UL);  /* flags only */
        return 0;
    }
    case NSK_DBG_READ:
        if ((unsigned long)c > 1024)
            return -EINVAL;
        return xcopy_p(me, (void *)b, p, (const void *)a, (size_t)c);
    case NSK_DBG_WRITE: {
        uint8_t tmp[256];
        size_t n = (size_t)c;
        if (n > sizeof(tmp))
            return -EINVAL;
        if (xcopy_p(0, tmp, me, (const void *)b, n))
            return -EFAULT;
        for (size_t done = 0; done < n; ) {     /* through the kernel's view: text is read-only */
            uint64_t va = (uint64_t)a + done;
            size_t chunk = PAGE_SIZE - (va & (PAGE_SIZE - 1));
            uint8_t *kd = mmu_user_ptr(p, va, 0);
            if (!kd)
                return -EFAULT;
            if (chunk > n - done)
                chunk = n - done;
            memcpy(kd, tmp + done, chunk);
            mmu_sync_code(kd, chunk);
            done += chunk;
        }
        mmu_flush_icache();
        return 0;
    }
    case NSK_DBG_NEXTPAGE: {
        uint64_t va = mmu_user_next(p, (uint64_t)a & ~(PAGE_SIZE - 1));
        if (va == ~0UL || va >= USER_LIMIT)
            return -ESRCH;
        return xcopy(current, (void *)b, 0, &va, sizeof(va));
    }
#endif
    }
    return -EINVAL;
}

#ifndef NSK_RV32
static long k_info(long kind, long index, void *ubuf)
{
    union { struct nsk_thread_info t; struct nsk_name_info n; struct nsk_sys_info s; } u;
    size_t size;
    memset(&u, 0, sizeof(u));
    if (kind == NSK_INFO_THREAD) {
        if (index < 0 || index >= MAX_THREADS)
            return -EINVAL;
        struct thread *t = &threads[index];
        if (t->state == STATE_DEAD)
            return -ESRCH;
        struct process *p = t->state == STATE_ZOMBIE ? t->zproc : t->proc;
        u.t.tid = t->tid;
        u.t.pid = p ? p->pid : 0;
        u.t.prio = t->prio;
        u.t.base_prio = t->base_prio;
        u.t.policy = t->policy;
        u.t.state = t->state;
        u.t.stack_kb = (unsigned)((t->proc ? t->ustack_size : t->stack_size) / 1024);
        u.t.has_fp = t->fp != 0;
        u.t.cpu_ms = t->cpu_ticks * 1000 / TICK_HZ;
        u.t.cpu = t->cpu;
        u.t.runmask = t->runmask;
        memcpy(u.t.name, t->name, sizeof(u.t.name));
        size = sizeof(u.t);
    } else if (kind == NSK_INFO_NAME) {
        if (index < 0 || index >= MAX_NAMES)
            return -EINVAL;
        if (!names[index].chid)
            return -ESRCH;
        struct process *o = channels[names[index].chid - 1].owner;
        memcpy(u.n.path, names[index].path, sizeof(u.n.path));
        u.n.chid = names[index].chid;
        u.n.pid = o ? o->pid : 0;
        size = sizeof(u.n);
    } else if (kind == NSK_INFO_SYS) {
        u.s.thread_switches = ctx_switches;
        u.s.fp_switches = fp_switches;
        u.s.heap_free_kb = kheap_free() / 1024;
        u.s.heap_kb = kheap_size() / 1024;
        u.s.pages_free = page_free_count();
        u.s.max_threads = MAX_THREADS;
        u.s.max_names = MAX_NAMES;
        u.s.pages_total = page_total_count();
        u.s.online_cpus = online_cpus;
        size = sizeof(u.s);
    } else {
        return -EINVAL;
    }
    return xcopy(current, ubuf, 0, &u, size);
}

#endif


/* The rcvid a server gets: the client's thread and which of its sends this
 * is. (MAX_THREADS is below 256.) */
static long rcvid_of(const struct thread *client)
{
    return (long)client->tid | ((long)client->send_seq << 8);
}

/* Copy a client's message into a server's receive buffer and wake the server. */
static int deliver(struct thread *server, struct thread *client)
{
    size_t n = client->sbytes < server->rbuf_len ? client->sbytes : server->rbuf_len;
    if (xcopy(server, server->rbuf, client, client->smsg, n))   /* a buffer may have been unmapped */
        return -EFAULT;
    if (server->rinfo) {
        struct _msg_info mi = { 0 };
        mi.pid = client->proc ? client->proc->pid : 0;
        mi.tid = client->tid;
        mi.chid = (int)(client->chan - channels) + 1;
        mi.scoid = mi.coid = client->send_coid;
        mi.msglen = (int32_t)n;
        mi.srcmsglen = (int32_t)client->sbytes;
        mi.dstmsglen = (int32_t)client->rbytes;
        mi.priority = client->prio;
        if (xcopy(server, server->rinfo, 0, &mi, sizeof(mi)))
            return -EFAULT;
    }
    server->ctx->x[0] = (uint64_t)rcvid_of(client);
    TRACE(TRACE_MSG_RECEIVE, server, client->tid, client->proc ? client->proc->pid : 0, (client->chan - channels) + 1);
    client->state = STATE_REPLY;
    server->run_prio = client->prio;            /* server inherits client priority */
    update_prio(server);
    return 0;
}

static long k_msg_send(long coid, const void *smsg, size_t sbytes, void *rmsg, size_t rbytes)
{
    struct channel *ch = chan_by_coid(coid);
    if (!ch)
        return -ESRCH;
    struct thread *c = current;
    if (!user_ok(c, smsg, sbytes, 0) || !user_ok(c, rmsg, rbytes, 1))
        return -EFAULT;
    c->chan = ch;
    c->send_seq = (uint16_t)((c->send_seq + 1) & 0x7fff);
    c->send_coid = (int)coid;
    c->smsg = smsg; c->sbytes = sbytes;
    c->rmsg = rmsg; c->rbytes = rbytes;
    TRACE(TRACE_MSG_SEND, c, (ch - channels) + 1, sbytes, ch->owner ? ch->owner->pid : 0);

    if (ch->recv_q) {
        struct thread *s = ch->recv_q;
        ch->recv_q = s->wnext;
        if (deliver(s, c)) {                /* the server gives up on this message too */
            s->ctx->x[0] = (uintptr_t)-EFAULT;
            make_ready(s);
            return -EFAULT;
        }
        hand_off(s);                        /* the server runs next, here */
    } else {
        insert_by_prio(&ch->send_q, c);
        c->state = STATE_SEND;
    }
    return 0;   /* real value is written by MsgReply */
}

static void take_pulse(struct channel *ch, struct thread *s)
{
    struct _pulse *p = &ch->pulses[ch->p_head];
    size_t n = sizeof(*p) < s->rbuf_len ? sizeof(*p) : s->rbuf_len;
    xcopy(s, s->rbuf, 0, p, n);
    s->ctx->x[0] = 0;
    s->run_prio = ch->pulse_prio[ch->p_head];
    update_prio(s);
    ch->p_head = (ch->p_head + 1) % PULSE_QLEN;
    ch->p_count--;
}

static long k_msg_receive(long chid, void *msg, size_t bytes, struct _msg_info *info)
{
    struct channel *ch = chan_by_id(chid);
    if (!ch)
        return -ESRCH;
    struct thread *s = current;
    if (!user_ok(s, msg, bytes, 1) || (info && !user_ok(s, info, sizeof(*info), 1)))
        return -EFAULT;
    s->rinfo = info;
    s->rbuf = msg;
    s->rbuf_len = bytes;
    s->chan = ch;

    if (ch->p_count) {
        take_pulse(ch, s);
        return 0;
    }
    if (ch->send_q) {
        struct thread *c = ch->send_q;
        ch->send_q = c->wnext;
        if (deliver(s, c)) {
            c->ctx->x[0] = (uintptr_t)-EFAULT;
            make_ready(c);
            return -EFAULT;
        }
        return rcvid_of(c);
    }
    struct thread **pp = &ch->recv_q;
    while (*pp) pp = &(*pp)->wnext;
    s->wnext = 0;
    *pp = s;
    s->state = STATE_RECEIVE;
    return 0;
}

static long k_msg_reply(long rcvid, long status, const void *msg, size_t bytes)
{
    struct thread *c = thread_by_id(rcvid & 0xff);
    if (!c || c->state != STATE_REPLY || !c->chan || c->chan->owner != current->proc ||
        c->send_seq != (uint16_t)(rcvid >> 8))
        return -ESRCH;                      /* not a client of this process (any more) */
    size_t n = bytes < c->rbytes ? bytes : c->rbytes;
    if (!msg && bytes)
        return -EFAULT;
    if (msg && n && xcopy(c, c->rmsg, current, msg, n))
        return -EFAULT;
    c->ctx->x[0] = (uint64_t)status;
    TRACE(TRACE_MSG_REPLY, current, c->tid, c->proc ? c->proc->pid : 0, status);
    current->run_prio = current->base_prio;
    update_prio(current);
    hand_off(c);                            /* back to the client, if it now ranks at least as high */
    return 0;
}

static long pulse_send(struct channel *ch, int prio, int code, int value)
{
    if (prio < 1) prio = 1;
    if (prio >= NPRIO) prio = NPRIO - 1;
    if (ch->p_count == PULSE_QLEN)
        return -EAGAIN;
    int slot = (ch->p_head + ch->p_count) % PULSE_QLEN;
    struct _pulse *p = &ch->pulses[slot];
    memset(p, 0, sizeof(*p));
    p->code = (int8_t)code;
    p->value.sival_int = value;
    ch->pulse_prio[slot] = (uint8_t)prio;
    ch->p_count++;
    TRACE(TRACE_MSG_PULSE, current, (ch - channels) + 1, code, value);

    if (ch->recv_q) {                           /* someone is waiting: hand it over */
        struct thread *s = ch->recv_q;
        ch->recv_q = s->wnext;
        take_pulse(ch, s);
        make_ready(s);
    }
    return 0;
}

static long k_msg_send_pulse(long coid, long prio, long code, long value)
{
    struct channel *ch = chan_by_coid(coid);
    if (!ch)
        return -ESRCH;
    return pulse_send(ch, (int)prio, (int)code, (int)value);
}

/* ---------------------------------------------------------------- sync objects
 *
 * The object itself (sync_t) is in the caller's memory; the kernel only
 * queues the waiters, keyed by (process, address). Mutex owner transitions
 * use aligned atomics against the same physical word as the EL0 fast path.
 */

static int sync_ok(uint64_t addr)
{
    return !(addr & 3) && user_ok(current, (void *)addr, sizeof(sync_t), 1);
}

static void sync_rd(struct thread *t, uint64_t addr, sync_t *s)
{
    xcopy(0, s, t, (const void *)addr, sizeof(*s));
}

static void sync_wr(struct thread *t, uint64_t addr, const sync_t *s)
{
    xcopy(t, (void *)addr, 0, s, sizeof(*s));
}

static void sync_wait(struct thread *t, int state, uint64_t addr)
{
    t->state = (uint8_t)state;
    t->sync_proc = t->proc;
    t->sync_addr = addr;
    t->sync_owner = 0;
    insert_by_prio(&sync_list, t);
}

static struct thread *sync_first(int state, struct process *p, uint64_t addr)
{
    for (struct thread *w = sync_list; w; w = w->wnext)
        if (w->state == state && w->sync_proc == p && w->sync_addr == addr)
            return w;
    return 0;
}

static unsigned *mutex_word(struct thread *t, uint64_t addr)
{
    addr += offsetof(sync_t, __owner);
#ifdef NSK_RV32
    return (unsigned *)(uintptr_t)addr;
#else
    return t->proc ? mmu_user_ptr(t->proc, addr, 1) : (unsigned *)addr;
#endif
}

/* Return 1 when acquired, 0 when queued, or a negative error. */
static int mutex_take(struct thread *t, uint64_t addr)
{
    unsigned *word = mutex_word(t, addr);
    if (!word) return -EFAULT;
    unsigned seen = __atomic_load_n(word, __ATOMIC_ACQUIRE);
    unsigned owner;
    for (;;) {
        owner = seen & ~_NTO_SYNC_WAITING;
        if (owner == (unsigned)t->tid) return -EDEADLK;
        unsigned next = owner ? (seen | _NTO_SYNC_WAITING) : (unsigned)t->tid;
        if (__atomic_compare_exchange_n(word, &seen, next, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            break;
    }
    if (!owner) return 1;
    sync_wait(t, STATE_MUTEX, addr);
    struct thread *o = thread_by_id(owner);
    TRACE(TRACE_MUTEX_LOCK, t, addr, owner, o ? o->prio : 0);
    if (o && o->proc == t->proc && o->state != STATE_ZOMBIE) {
        t->sync_owner = o;
        update_prio(o);
    }
    return 0;
}

static long mutex_release(struct thread *t, uint64_t addr)
{
    unsigned *word = mutex_word(t, addr);
    if (!word) return -EFAULT;
    if ((__atomic_load_n(word, __ATOMIC_ACQUIRE) & ~_NTO_SYNC_WAITING) != (unsigned)t->tid)
        return -EPERM;
    struct thread *w = sync_first(STATE_MUTEX, t->proc, addr);
    if (w) {                                    /* hand it straight to the first waiter */
        unlink_from(&sync_list, w);
        w->sync_owner = 0;
        int more = 0;
        for (struct thread *x = sync_list; x; x = x->wnext)
            if (x->state == STATE_MUTEX && x->sync_proc == t->proc && x->sync_addr == addr) {
                x->sync_owner = w;
                more = 1;
            }
        __atomic_store_n(word, (unsigned)w->tid | (more ? _NTO_SYNC_WAITING : 0), __ATOMIC_RELEASE);
        w->ctx->x[0] = (uint64_t)w->wake_status;
        w->wake_status = 0;
        make_ready(w);
        update_prio(w);
    } else {
        __atomic_store_n(word, 0, __ATOMIC_RELEASE);
    }
    update_prio(t);                             /* drop any inherited priority */
    return 0;
}

static long k_mutex_lock(uint64_t addr)
{
    if (!sync_ok(addr)) return -EFAULT;
    int r = mutex_take(current, addr);
    return r < 0 ? r : 0;
}

static long k_condvar_wait(uint64_t cv, uint64_t mx)
{
    if (!sync_ok(cv) || !sync_ok(mx))
        return -EFAULT;
    long r = mutex_release(current, mx);
    if (r)
        return r;
    sync_wait(current, STATE_CONDVAR, cv);
    current->sync_mutex = mx;
    return 0;
}

static long k_condvar_signal(uint64_t cv, int all)
{
    struct thread *w;
    while ((w = sync_first(STATE_CONDVAR, current->proc, cv)) != 0) {
        unlink_from(&sync_list, w);
        int r = mutex_take(w, w->sync_mutex);
        if (r) {     /* else it now waits for the mutex */
            w->ctx->x[0] = r < 0 ? r : 0;
            make_ready(w);
        }
        if (!all)
            break;
    }
    return 0;
}

static long k_sem_wait(uint64_t addr)
{
    sync_t s;
    if (!sync_ok(addr))
        return -EFAULT;
    sync_rd(current, addr, &s);
    if (s.__count > 0) {
        s.__count--;
        sync_wr(current, addr, &s);
    } else {
        sync_wait(current, STATE_SEM, addr);
    }
    return 0;
}

static long k_sem_post(uint64_t addr)
{
    sync_t s;
    if (!sync_ok(addr))
        return -EFAULT;
    struct thread *w = sync_first(STATE_SEM, current->proc, addr);
    if (w) {
        unlink_from(&sync_list, w);
        w->ctx->x[0] = 0;
        make_ready(w);
    } else {
        sync_rd(current, addr, &s);
        s.__count++;
        sync_wr(current, addr, &s);
    }
    return 0;
}

/* ---------------------------------------------------------------- timers
 *
 * QNX's timer calls. A timer is in one of two queues, as there: the
 * monotonic one ("MON"), for timers on CLOCK_MONOTONIC and for every timer
 * set to a relative time, and the time-of-day one ("TOD"), for timers on
 * CLOCK_REALTIME set to an absolute time, which a change of that clock
 * moves. The "queues" are one small table, looked through at each tick.
 */

#define MAX_TIMERS      64
#define TIMER_BUDGET    50          /* events per tick, as in QNX */
#define SIGEV_NSK_ALARM 100         /* inside the kernel only: the timer behind TimerAlarm */
#define CLOCK_REALTIME  0
#define CLOCK_SOFTTIME  1
#define CLOCK_MONOTONIC 2

static struct ktimer {
    int             used;
    struct process *owner;          /* NULL: a kernel thread's */
    int             tid;
    int             clockid;
    struct sigevent ev;
    int             armed;
    int             tod;            /* expire is on the real-time clock */
    int             absolute, fired;
    uint64_t        expire;         /* ns, on the monotonic clock or the real-time one */
    uint64_t        interval;
    unsigned        overruns;
} timers[MAX_TIMERS];
static int timers_armed;
static int timer_scan;              /* where the last tick stopped: the next begins there */

static uint64_t realtime_now(void)
{
    return (uint64_t)((int64_t)timer_ns() + realtime_offset);
}

static int clock_ok(long id)
{
    return id == CLOCK_REALTIME || id == CLOCK_SOFTTIME || id == CLOCK_MONOTONIC;
}

static struct ktimer *timer_by_id(long id)
{
    if (id < 1 || id > MAX_TIMERS || !timers[id - 1].used || timers[id - 1].owner != current->proc ||
        timers[id - 1].ev.sigev_notify == SIGEV_NSK_ALARM)
        return 0;
    return &timers[id - 1];
}

static void timer_stop(struct ktimer *k)
{
    if (k->armed) {
        k->armed = 0;
        timers_armed--;
    }
}

static struct ktimer *timer_new(int clockid, const struct sigevent *ev)
{
    for (int i = 0; i < MAX_TIMERS; i++)
        if (!timers[i].used) {
            struct ktimer *k = &timers[i];
            memset(k, 0, sizeof(*k));
            k->used = 1;
            k->owner = current->proc;
            k->tid = current->tid;
            k->clockid = clockid;
            k->ev = *ev;
            return k;
        }
    return 0;
}

static long k_timer_create(long clockid, const struct sigevent *uev)
{
    struct sigevent ev;
    struct ktimer *k;

    if (!clock_ok(clockid))
        return -EINVAL;
    if (!uev || xcopy(0, &ev, current, uev, sizeof(ev)))
        return -EFAULT;                         /* (QNX: no event means SIGALRM; there are no signals here) */
    if (ev.sigev_notify != SIGEV_PULSE && ev.sigev_notify != SIGEV_NONE)
        return -EINVAL;
    if (ev.sigev_notify == SIGEV_PULSE && !chan_by_coid(ev.sigev_coid))
        return -ESRCH;
    if (!(k = timer_new((int)clockid, &ev)))
        return -EAGAIN;
    return (long)(k - timers) + 1;
}

static long k_timer_destroy(long id)
{
    struct ktimer *k = timer_by_id(id);
    if (!k)
        return -EINVAL;
    timer_stop(k);
    k->used = 0;
    return 0;
}

static uint64_t timer_remaining(const struct ktimer *k)
{
    uint64_t now = k->tod ? realtime_now() : timer_ns();
    return !k->armed ? 0 : k->expire > now ? k->expire - now : 1;
}

/* Start or stop it. it->nsec 0: stop. */
static void timer_set(struct ktimer *k, unsigned flags, const struct _itimer *it)
{
    timer_stop(k);
    k->fired = 0;
    k->overruns = 0;
    if (!it->nsec)
        return;
    k->absolute = (flags & TIMER_ABSTIME) != 0;
    k->tod = k->absolute && k->clockid != CLOCK_MONOTONIC;
    k->expire = k->absolute ? it->nsec : timer_ns() + it->nsec;
    k->interval = it->interval_nsec;
    if (k->interval && k->interval < 1000000)
        k->interval = 1000000;                  /* no faster than the tick */
    k->armed = 1;
    timers_armed++;
}

static long k_timer_settime(long id, unsigned long flags, const struct _itimer *uit, struct _itimer *uold)
{
    struct ktimer *k = timer_by_id(id);
    struct _itimer it, old;

    if (!k)
        return -EINVAL;
    if (uit && xcopy(0, &it, current, uit, sizeof(it)))
        return -EFAULT;
    old.nsec = timer_remaining(k);
    old.interval_nsec = k->interval;
    if (uold && xcopy(current, uold, 0, &old, sizeof(old)))
        return -EFAULT;
    if (uit)
        timer_set(k, (unsigned)flags, &it);
    return 0;
}

static long k_timer_info(long pid, long id, unsigned long flags, struct _timer_info *uinfo)
{
    struct ktimer *k = timer_by_id(id);
    struct _timer_info ti;

    if (!k || (pid && (!current->proc || pid != current->proc->pid)))
        return -EINVAL;
    memset(&ti, 0, sizeof(ti));
    ti.itime.nsec = k->armed ? (k->tod || k->clockid == CLOCK_MONOTONIC ? k->expire :
                                (uint64_t)((int64_t)k->expire + realtime_offset)) : 0;
    ti.itime.interval_nsec = ti.otime.interval_nsec = k->interval;
    ti.otime.nsec = timer_remaining(k);
    ti.flags = (k->armed ? _NTO_TI_ACTIVE : 0) | (k->absolute ? _NTO_TI_ABSOLUTE : 0) |
               (k->tod ? _NTO_TI_TOD_BASED : 0) | (k->fired && !k->armed ? _NTO_TI_EXPIRED : 0);
    ti.tid = k->tid;
    ti.notify = k->ev.sigev_notify;
    ti.clockid = k->clockid;
    ti.overruns = k->overruns;
    ti.event = k->ev;
    if (uinfo && xcopy(current, uinfo, 0, &ti, sizeof(ti)))
        return -EFAULT;
    if (flags & _NTO_TIMER_RESET_OVERRUNS)
        k->overruns = 0;
    return id;
}

#ifndef NSK_RV32
static long k_timer_alarm(long clockid, const struct _itimer *uit, struct _itimer *uold)
{
    struct ktimer *k = 0;
    struct _itimer it = { 0, 0 }, old = { 0, 0 };
    struct sigevent ev;

    if (!clock_ok(clockid) || !current->proc)
        return -EINVAL;
    if (uit && xcopy(0, &it, current, uit, sizeof(it)))
        return -EFAULT;
    for (int i = 0; i < MAX_TIMERS; i++)
        if (timers[i].used && timers[i].owner == current->proc && timers[i].ev.sigev_notify == SIGEV_NSK_ALARM)
            k = &timers[i];
    if (k) {
        old.nsec = timer_remaining(k);
        old.interval_nsec = k->interval;
    }
    if (uold && xcopy(current, uold, 0, &old, sizeof(old)))
        return -EFAULT;
    if (!it.nsec) {                             /* cancel */
        if (k) {
            timer_stop(k);
            k->used = 0;
        }
        return 0;
    }
    memset(&ev, 0, sizeof(ev));
    ev.sigev_notify = SIGEV_NSK_ALARM;
    if (!k && !(k = timer_new((int)clockid, &ev)))
        return -EAGAIN;
    k->clockid = (int)clockid;
    timer_set(k, 0, &it);
    return 0;
}

#endif
/* It has expired: deliver its event, and set it for the next time or stop it.
 * now: on the timer's clock. */
static void timer_fire(struct ktimer *k, uint64_t now)
{
    unsigned missed = 0;

#ifndef NSK_RV32
    if (k->ev.sigev_notify == SIGEV_NSK_ALARM) {
        struct process *p = k->owner;
        timer_stop(k);
        k->used = 0;
        kprintf("pid %d (%s): alarm clock\n", p->pid, p->name);
        kill_process(p);                        /* SIGALRM's default action */
        return;
    }
#endif
    if (k->ev.sigev_notify == SIGEV_PULSE) {
        struct channel *ch = chan_by_coid(k->ev.sigev_coid);
        if (!ch || pulse_send(ch, k->ev.sigev_priority, k->ev.sigev_code, k->ev.sigev_value.sival_int))
            missed = 1;                         /* the channel is gone, or its queue is full */
    }
    k->fired = 1;
    if (!k->interval) {
        timer_stop(k);
    } else {
        k->expire += k->interval;
        if (k->expire <= now) {                 /* whole periods went by: no event for each of those */
            uint64_t n = (now - k->expire) / k->interval + 1;
            missed += (unsigned)n;
            k->expire += n * k->interval;
        }
    }
    k->overruns += missed;
}

/* Fire up to `max` expired timers of one queue; how many it was */
static int timers_run(int tod, int max, uint64_t now)
{
    int fired = 0;
    for (int i = 0; i < MAX_TIMERS && fired < max; i++) {
        struct ktimer *k = &timers[(timer_scan + i) % MAX_TIMERS];
        if (k->used && k->armed && k->tod == tod && k->expire <= now) {
            timer_fire(k, now);
            fired++;
        }
    }
    return fired;
}

static void timeout_fire(struct thread *t);

/* At each tick. At most 50 timer events, shared as QNX does it: up to 25
 * from the monotonic queue, then from the time-of-day queue what the budget
 * still holds, then the monotonic queue again with the rest. What is left
 * over fires at the next tick: a timer may be late, never early. */
static void timers_tick(void)
{
    uint64_t mono = timer_ns();

    if (timeouts_active)
        for (int i = 0; i < MAX_THREADS; i++)
            if (threads[i].tmo_active && threads[i].tmo_deadline <= mono)
                timeout_fire(&threads[i]);
    if (timers_armed) {
        int budget = TIMER_BUDGET;
        budget -= timers_run(0, TIMER_BUDGET / 2, mono);
        budget -= timers_run(1, budget, (uint64_t)((int64_t)mono + realtime_offset));
        if (budget > 0)
            timers_run(0, budget, mono);
        timer_scan = (timer_scan + 1) % MAX_TIMERS;
    }
}

/* A process has ended: its timers go with it */
static void timers_release(struct process *p)
{
    for (int i = 0; i < MAX_TIMERS; i++)
        if (timers[i].used && timers[i].owner == p) {
            timer_stop(&timers[i]);
            timers[i].used = 0;
        }
}

/* ---- TimerTimeout ---- */

#define TIMEOUT_STATES  ((1u << STATE_SEND) | (1u << STATE_REPLY) | (1u << STATE_RECEIVE) | \
                         (1u << STATE_NANOSLEEP) | (1u << STATE_JOIN) | (1u << STATE_MUTEX) | \
                         (1u << STATE_CONDVAR) | (1u << STATE_SEM))

static long k_timer_timeout(long clockid, unsigned long flags, const struct sigevent *uev,
                            const uint64_t *untime, uint64_t *uotime)
{
    struct thread *t = current;
    struct sigevent ev;
    uint64_t ns = 0, mono = timer_ns(), left = 0;

    if (!clock_ok(clockid) || (flags & ~(unsigned long)(TIMEOUT_STATES | TIMER_ABSTIME)))
        return -EINVAL;
    if (uev) {
        if (xcopy(0, &ev, current, uev, sizeof(ev)))
            return -EFAULT;
        if (ev.sigev_notify != SIGEV_UNBLOCK)
            return -EINVAL;                     /* the only thing a timeout does here */
    }
    if (untime && xcopy(0, &ns, current, untime, sizeof(ns)))
        return -EFAULT;
    if (t->tmo_flags && t->tmo_deadline > mono)
        left = t->tmo_deadline - mono;
    if (uotime && xcopy(current, uotime, 0, &left, sizeof(left)))
        return -EFAULT;
    t->tmo_flags = (unsigned)flags & TIMEOUT_STATES;
    if (!untime)
        t->tmo_deadline = 0;                    /* do not wait at all */
    else if (!(flags & TIMER_ABSTIME))
        t->tmo_deadline = mono + ns;
    else if (clockid == CLOCK_MONOTONIC)
        t->tmo_deadline = ns;
    else                                        /* a time of day: how far off it is now */
        t->tmo_deadline = (uint64_t)((int64_t)ns - realtime_offset);
    return 0;
}

/* The time is up for a thread blocked with a timeout: take it out of what
 * it waits in, and let its kernel call return ETIMEDOUT. */
static void timeout_fire(struct thread *t)
{
    t->tmo_active = 0;
    timeouts_active--;
    if (t->tmo_state == STATE_CONDVAR && t->state != STATE_CONDVAR)
        return;                                 /* a condvar wait that was signalled and now waits
                                                   for its mutex: that wait has no timeout */
    if (t->state >= 32 || !(t->tmo_mask & (1u << t->state)))
        return;                                 /* a send that a server has taken in the meantime,
                                                   and waiting for the reply was not to time out */
    switch (t->state) {
    case STATE_SEND:
        unlink_from(&t->chan->send_q, t);
        break;
    case STATE_RECEIVE:
        unlink_from(&t->chan->recv_q, t);
        break;
    case STATE_REPLY:                           /* the server's MsgReply will find nobody (ESRCH) */
        break;
    case STATE_NANOSLEEP:
        unlink_from(&sleep_list, t);
        break;
    case STATE_JOIN:
        if (t->join_target)
            unlink_from(&t->join_target->joiners, t);
        t->join_target = 0;
        break;
    case STATE_MUTEX: {
        struct thread *owner = t->sync_owner;
        unlink_from(&sync_list, t);
        t->sync_owner = 0;
        t->state = STATE_READY;                 /* (so that it no longer counts as a waiter) */
        if (owner)
            update_prio(owner);
        break;
    }
    case STATE_CONDVAR: {
        unlink_from(&sync_list, t);
        int r = mutex_take(t, t->sync_mutex);   /* it returns holding the mutex, as from any wait */
        if (r == 0) {                           /* which someone else has: wait for it */
            t->wake_status = -ETIMEDOUT;
            return;
        }
        break;
    }
    case STATE_SEM:
        unlink_from(&sync_list, t);
        break;
    default:
        return;
    }
    t->ctx->x[0] = (uintptr_t)-ETIMEDOUT;
    make_ready(t);
}

/* After every kernel call of a thread that has asked for a timeout: if the
 * call blocked in one of the states asked for, the timeout runs from here;
 * in any case the asking is used up. */
static void timeout_after_call(struct thread *t)
{
    unsigned flags = t->tmo_flags;

    t->tmo_flags = 0;
    if (t->state >= 32 || !(flags & (1u << t->state)))
        if (!(t->state == STATE_SEND && (flags & (1u << STATE_REPLY))))
            return;                             /* (a send waiting to be received may yet wait for its reply) */
    t->tmo_state = t->state;
    t->tmo_mask = flags;
    t->tmo_active = 1;
    timeouts_active++;
    if (t->tmo_deadline <= timer_ns())
        timeout_fire(t);
}

/* ---------------------------------------------------------------- interrupts */

/* Interrupts are delivered as pulses. Kernel threads may attach any;
 * a process needs I/O privilege, and what it attached is detached when it
 * ends. */
static long k_interrupt_attach_event(long intr, const struct sigevent *uev, long flags)
{
    struct sigevent ev;
    if (current->proc && !current->proc->io)
        return -EPERM;
    if (!uev || xcopy(0, &ev, current, uev, sizeof(ev)))
        return -EFAULT;
    if (intr < 32 || intr >= gic_num_irqs() || ev.sigev_notify != SIGEV_PULSE)
        return -EINVAL;
    if (irq_events[intr].sigev_notify)
        return -EBUSY;
    if (!chan_by_coid(ev.sigev_coid))
        return -ESRCH;
#ifdef NSK_RV32
    int err = rv_attach(intr, flags & NSK_INTR_FLAGS_EDGE);
    if (err)
        return err;
#endif
    irq_events[intr] = ev;
    irq_owner[intr] = current->proc;
#ifndef NSK_RV32
    gic_set_edge((int)intr, (flags & NSK_INTR_FLAGS_EDGE) != 0);
    gic_enable((int)intr);
#endif
    return intr;                                /* id */
}

static int irq_mine(long intr)
{
    return intr >= 32 && intr < gic_num_irqs() && irq_events[intr].sigev_notify &&
           irq_owner[intr] == current->proc;
}

static long k_interrupt_unmask(long intr)
{
    if (!irq_mine(intr))
        return -EINVAL;
    gic_enable((int)intr);
    return 0;
}

/* 0 when the interrupt's pulse is in its driver's queue. */
static int irq_pulse(int id)
{
    struct sigevent *ev = &irq_events[id];
    struct channel *ch = chan_by_coid(ev->sigev_coid);
    return ch ? (int)pulse_send(ch, ev->sigev_priority, ev->sigev_code, ev->sigev_value.sival_int) : -ESRCH;
}

static void irq_resend(void)
{
    for (int id = 32; id < MAX_IRQS && irq_unsent_n; id++) {
        if (!irq_unsent[id])
            continue;
        if (irq_events[id].sigev_notify != SIGEV_PULSE || irq_pulse(id) != -EAGAIN)
            irq_unsent[id] = 0, irq_unsent_n--;         /* sent, or nobody is left to send it to */
    }
}

static void irq_detach(int intr)
{
    gic_disable(intr);
    if (irq_unsent[intr])
        irq_unsent[intr] = 0, irq_unsent_n--;
    irq_events[intr].sigev_notify = 0;
    irq_owner[intr] = 0;
}

static long k_interrupt_detach(long intr)
{
    if (!irq_mine(intr))
        return -EINVAL;
    irq_detach((int)intr);
    return 0;
}

/* A process has ended: give back what it held in the kernel. */
static void release_process(struct process *p)
{
    for (int i = 32; i < MAX_IRQS; i++)
        if (irq_events[i].sigev_notify && irq_owner[i] == p)
            irq_detach(i);
    timers_release(p);
    /* Its connections close. Each server is told with a pulse, so it can
     * drop what it kept for that connection (an open file, a socket). */
    for (int i = 0; i < MAX_CONNECTS; i++)
        if (connects[i] && conn_owner[i] == p) {
            struct channel *ch = chan_by_id(connects[i]);
            if (ch && ch->owner != p)
                pulse_send(ch, 10, _PULSE_CODE_DISCONNECT, i + 1);
            connects[i] = 0;
        }
    for (int i = 0; i < MAX_CHANNELS; i++)
        if (channels[i].used && channels[i].owner == p)
            channel_destroy(&channels[i]);
    for (int i = 0; i < MAX_THREADS; i++)       /* its ended threads nobody joined */
        if (threads[i].state == STATE_ZOMBIE && threads[i].zproc == p)
            threads[i].state = STATE_DEAD;
}

/* ---------------------------------------------------------------- debug */

static void dump_threads(void)
{
    kprintf("  tid pid name             prio pol  state      stack fp  cpu(ms)\n");
    for (int i = 0; i < MAX_THREADS; i++) {
        struct thread *t = &threads[i];
        if (t->state == STATE_DEAD)
            continue;
        char pid[8] = "  -";
        if (t->proc)
            ksnprintf(pid, sizeof(pid), "%3d", t->proc->pid);
        kprintf("  %3d %s %-16s %3d%c %-4s %-9s %5luK %-2s %8llu\n", t->tid, pid, t->name, t->prio,
                t->prio != t->base_prio ? '*' : ' ',
                t->policy == SCHED_FIFO ? "FIFO" : "RR",
                state_names[t->state],
                (t->proc ? t->ustack_size : t->stack_size) / 1024, t->fp ? "fp" : "-",
                t->cpu_ticks * 1000 / TICK_HZ);
    }
    for (int i = 0; i < MAX_NAMES; i++)
        if (names[i].chid) {
            struct process *o = channels[names[i].chid - 1].owner;
            kprintf("  name %-12s channel %d, owner ", names[i].path, names[i].chid);
            if (o)
                kprintf("pid %d\n", o->pid);
            else
                kprintf("a kernel thread\n");
        }
    kprintf("  switches: %llu thread, %llu with FP save/restore; heap %lu of %lu KiB free; "
            "%zu pages free\n",
            ctx_switches, fp_switches, kheap_free() / 1024, kheap_size() / 1024,
            page_free_count());
}

/* ---------------------------------------------------------------- dispatch */

static long kernel_call(struct frame *f)
{
    long a0 = (long)f->x[0], a1 = (long)f->x[1], a2 = (long)f->x[2];
    long a3 = (long)f->x[3], a4 = (long)f->x[4];

#ifdef NSK_RV32
    switch (f->x[7]) {
#else
    switch (f->x[8]) {
#endif
    case __KER_THREAD_CREATE:
#ifndef NSK_RV32
        if (current->proc) {                    /* a new EL0 thread in the caller's process */
            struct _thread_attr at;
            char name[THREAD_NAME_LEN];
            if (a2 && xcopy(0, &at, current, (const void *)a2, sizeof(at)))
                return -EFAULT;
            if (a3 && copy_in_str(current, name, (const char *)a3, sizeof(name)) < 0)
                return -EFAULT;
            return proc_thread_create(current->proc, (uint64_t)a0, a1, 0, a2 ? &at : 0,
                                      current->base_prio, current->policy,
                                      a3 ? name : current->name);
        }
#endif
        return kthread_create((void *(*)(void *))a0, (void *)a1,
                              (const struct _thread_attr *)a2,
                              current->base_prio, current->policy, (const char *)a3);
    case __KER_THREAD_DESTROY:
        current->exit_status = (void *)a2;
        if (a0 == -1 && current->proc) {        /* process exit */
            current->proc->exit_code = (int)a2;
            kill_process(current->proc);
        } else {
            thread_kill(current);
        }
        return 0;
    case __KER_THREAD_JOIN:
        return k_thread_join(a0, (void **)a1);
    case __KER_THREAD_DETACH:
        return k_thread_detach(a0);
    case __KER_THREAD_SELF:
        return current->tid;
    case __KER_THREAD_NAME: {
        struct thread *t = a0 ? thread_by_id(a0) : current;
        char name[THREAD_NAME_LEN];
        if (!t || !a1)
            return -EINVAL;
        if (copy_in_str(current, name, (const char *)a1, sizeof(name)) < 0)
            return -EFAULT;
        set_name(t, name);
        return 0;
    }
    case __KER_NSK_CPU:
        return cpu_id();
#ifndef NSK_RV32
    case __KER_NSK_POWER:
        return psci_power((int)a0);
#endif
    case __KER_NSK_RUNMASK: {
        unsigned old = current->runmask;
        if ((unsigned long)a0 & ~(unsigned long)online_cpus)
            return -EINVAL;
        if (a0) current->runmask = (unsigned)a0;
        return old;
    }
    case __KER_SCHED_YIELD:
        current->yield = 1;
        return 0;
    case __KER_SCHED_SET: {
        struct thread *t = a0 ? thread_by_id(a0) : current;
        if (!t || a2 < 1 || a2 >= NPRIO || (a1 && a1 != SCHED_FIFO && a1 != SCHED_RR))
            return -EINVAL;
        if (a1) t->policy = (uint8_t)a1;
        t->base_prio = t->run_prio = (uint8_t)a2;
        update_prio(t);
        return 0;
    }
    case __KER_SCHED_GET: {
        struct thread *t = a0 ? thread_by_id(a0) : current;
        struct sched_param sp = { 0 };
        if (!t)
            return -ESRCH;
        sp.sched_priority = t->base_prio;
        sp.sched_curpriority = t->prio;
        if (a1 && xcopy(current, (void *)a1, 0, &sp, sizeof(sp)))
            return -EFAULT;
        return t->policy;
    }
    case __KER_SYNC_MUTEX_LOCK:
        return k_mutex_lock((uint64_t)a0);
    case __KER_SYNC_MUTEX_UNLOCK:
        return sync_ok((uint64_t)a0) ? mutex_release(current, (uint64_t)a0) : -EFAULT;
    case __KER_SYNC_CONDVAR_WAIT:
        return k_condvar_wait((uint64_t)a0, (uint64_t)a1);
    case __KER_SYNC_CONDVAR_SIGNAL:
        return k_condvar_signal((uint64_t)a0, (int)a1);
    case __KER_SYNC_SEM_WAIT:
        return k_sem_wait((uint64_t)a0);
    case __KER_SYNC_SEM_POST:
        return k_sem_post((uint64_t)a0);
    case __KER_NANOSLEEP:
#ifdef NSK_RV32
        return k_nanosleep((uint32_t)a0 | ((uint64_t)(uint32_t)a1 << 32));
    case __KER_CLOCK_TIME: {            /* 64 bits do not fit a0: the caller gives a place for them */
        uint64_t now = timer_ns();
        return xcopy(current, (void *)a0, 0, &now, sizeof(now));
    }
#else
        return k_nanosleep((uint64_t)a0);
    case __KER_CLOCK_TIME:
        return (long)timer_ns();
#endif
    case __KER_TIMER_CREATE:
        return k_timer_create(a0, (const struct sigevent *)a1);
    case __KER_TIMER_DESTROY:
        return k_timer_destroy(a0);
    case __KER_TIMER_SETTIME:
        return k_timer_settime(a0, (unsigned long)a1, (const struct _itimer *)a2, (struct _itimer *)a3);
    case __KER_TIMER_INFO:
        return k_timer_info(a0, a1, (unsigned long)a2, (struct _timer_info *)a3);
#ifndef NSK_RV32
    case __KER_TIMER_ALARM:
        return k_timer_alarm(a0, (const struct _itimer *)a1, (struct _itimer *)a2);
#endif
    case __KER_TIMER_TIMEOUT:
        return k_timer_timeout(a0, (unsigned long)a1, (const struct sigevent *)a2, (const uint64_t *)a3, (uint64_t *)a4);
    case __KER_CLOCK_REALTIME: {
#ifdef NSK_RV32
        /* a0: where the new time is, or 0 to leave the clock; a1: where the time before goes, or 0.
         * Both are looked at before anything changes: a bad one must not fault in here, with the lock held. */
        uint64_t value = 0, before = realtime_now();
        if (a0 && xcopy(0, &value, current, (const void *)a0, sizeof(value)))
            return -EFAULT;
        if (value > INT64_MAX)
            return -EINVAL;
        if (a1 && xcopy(current, (void *)a1, 0, &before, sizeof(before)))
            return -EFAULT;
        if (a0)
            realtime_offset = (int64_t)value - (int64_t)timer_ns();
#else
        /* The real-time clock is the time since boot plus a difference that
         * changes when someone sets the clock. a0: 0 read, 1 set to a1. */
        if (!a0)
            return (long)((int64_t)timer_ns() + realtime_offset);
        if (current->proc && !current->proc->io)
            return -EPERM;
        if (a1 < 0)
            return -EINVAL;
        realtime_offset = (int64_t)a1 - (int64_t)timer_ns();
#endif
        return 0;
    }
    case __KER_CHANNEL_CREATE:
        return k_channel_create();
    case __KER_CONNECT_ATTACH:
        return k_connect_attach(a0);
    case __KER_MSG_SEND:
        return k_msg_send(a0, (const void *)a1, (size_t)a2, (void *)a3, (size_t)a4);
    case __KER_MSG_RECEIVE:
        return k_msg_receive(a0, (void *)a1, (size_t)a2, (struct _msg_info *)a3);
    case __KER_MSG_REPLY:
        return k_msg_reply(a0, a1, (const void *)a2, (size_t)a3);
    case __KER_MSG_SEND_PULSE:
        return k_msg_send_pulse(a0, a1, a2, a3);
#ifndef NSK_RV32
    case __KER_NSK_RUN: {
        char path[CMDLINE_LEN], stdio[NAME_LEN] = "/dev/ser1";      /* the path, and arguments if any */
        if (copy_in_str(current, path, (const char *)a0, sizeof(path)) < 0)
            return -EFAULT;
        if (a4) {
            if (copy_in_str(current, stdio, (const char *)a4, sizeof(stdio)) < 0)
                return -EFAULT;
        } else if (current->proc) {
            memcpy(stdio, current->proc->stdio, sizeof(stdio));     /* inherit */
        }
        /* only kernel threads and privileged processes can pass privilege on */
        int io = (a3 & NSK_RUN_IO) && (!current->proc || current->proc->io);
        if ((a3 & NSK_RUN_IO) && !io)
            return -EPERM;
        int pid = proc_spawn(path, a1, a2, io, stdio);
        if (pid > 0)
            trace_proc_start(current->proc ? (uint32_t)current->proc->pid : 0, (uint32_t)pid);
        if (pid > 0 && (a3 & NSK_RUN_STOPPED))
            proc_stop(proc_by_pid(pid), 0, 5, 0);       /* its thread has not run yet */
        return pid;
    }
    case __KER_NSK_RUN_IMAGE: {
        struct nsk_run_image r;
        char name[CMDLINE_LEN], stdio[NAME_LEN] = "/dev/ser1";
        if (xcopy(0, &r, current, (const void *)a0, sizeof(r)) ||
            copy_in_str(current, name, r.name, sizeof(name)) < 0)
            return -EFAULT;
        if (r.size < 64 || r.size > (2u << 20))
            return -ENOEXEC;
        if (current->proc)
            memcpy(stdio, current->proc->stdio, sizeof(stdio));
        int io = (r.flags & NSK_RUN_IO) && (!current->proc || current->proc->io);
        if ((r.flags & NSK_RUN_IO) && !io)
            return -EPERM;
        uint8_t *copy = kmalloc(r.size);            /* the loader reads kernel memory */
        if (!copy)
            return -ENOMEM;
        int pid = xcopy(0, copy, current, r.image, r.size) ? -EFAULT :
                  proc_spawn_image(copy, r.size, name, r.arg0, r.arg1, io, stdio);
        kfree(copy);
        if (pid > 0)
            trace_proc_start(current->proc ? (uint32_t)current->proc->pid : 0, (uint32_t)pid);
        if (pid > 0 && (r.flags & NSK_RUN_STOPPED))
            proc_stop(proc_by_pid(pid), 0, 5, 0);
        return pid;
    }
#endif
    case __KER_NSK_KILL: {
        struct process *p = proc_by_pid((int)a0);
        if (!p)
            return -ESRCH;
        p->exit_signal = 9;
        kill_process(p);                        /* may be the caller's own */
        return 0;
    }
    case __KER_NSK_LOG: {
        char tmp[256];
        size_t len = (size_t)a3 < sizeof(tmp) ? (size_t)a3 : sizeof(tmp);
        if (a0 == 1) {                          /* add */
            if (xcopy(0, tmp, current, (const void *)a2, len))
                return -EFAULT;
            klog_add(tmp, len);
            return (long)len;
        }
        uint64_t pos;
        if (xcopy(0, &pos, current, (const void *)a1, sizeof(pos)))
            return -EFAULT;
        long n = klog_read(&pos, tmp, len);
        if (xcopy(current, (void *)a2, 0, tmp, (size_t)n) ||
            xcopy(current, (void *)a1, 0, &pos, sizeof(pos)))
            return -EFAULT;
        return n;
    }
    case __KER_NSK_DEBUG:
        return k_debug((int)a0, (int)a1, a2, a3, a4);
    case __KER_NSK_STDIO: {
        const char *path = current->proc ? current->proc->stdio : "/dev/ser1";
        size_t n = strlen(path) + 1;
        if ((size_t)a1 < n)
            return -EINVAL;
        return xcopy(current, (void *)a0, 0, path, n);
    }
    case __KER_NSK_CMDLINE: {
        const char *line = current->proc ? current->proc->cmdline : "";
        size_t n = strlen(line) + 1;
        if ((size_t)a1 < n)
            return -EINVAL;
        return xcopy(current, (void *)a0, 0, line, n);
    }
#ifndef NSK_RV32
    case __KER_NSK_INFO:
        return k_info(a0, a1, (void *)a2);
#endif
    case __KER_MMAP_ANON:
        return proc_mmap_anon(current->proc, (size_t)a0, a1 == 1);
    case __KER_MUNMAP:
        return proc_munmap(current->proc, (uint64_t)a0, (size_t)a1);
#ifndef NSK_RV32
    case __KER_MMAP_DMA: {
        uint64_t phys = 0;
        if (!user_ok(current, (void *)a1, sizeof(phys), 1))
            return -EFAULT;
        long va = proc_mmap_dma(current->proc, (size_t)a0, &phys, a2 == 1);
        if (va > 0)
            xcopy(current, (void *)a1, 0, &phys, sizeof(phys));
        return va;
    }
    case __KER_NSK_DMA_FREE:
        return proc_munmap_dma(current->proc, (uint64_t)a0, (size_t)a1);
#endif
    case __KER_INTERRUPT_ATTACH_EVENT:
        return k_interrupt_attach_event(a0, (const struct sigevent *)a1, a2);
    case __KER_INTERRUPT_DETACH:
        return k_interrupt_detach(a0);
#ifndef NSK_RV32
    case __KER_MMAP_DEVICE:
        return proc_mmap_device(current->proc, (uint64_t)a0, (size_t)a1);
#endif
    case __KER_CHANNEL_DESTROY:
        return k_channel_destroy(a0);
    case __KER_CONNECT_DETACH:
        return k_connect_detach(a0);
    case __KER_PATH_ATTACH:
        return k_path_attach((const char *)a0, a1);
    case __KER_PATH_OPEN:
        return k_path_open((const char *)a0);
    case __KER_INTERRUPT_UNMASK:
        return k_interrupt_unmask(a0);
    case __KER_DEBUG_THREADS:
        dump_threads();
        return 0;
#ifndef NSK_RV32
    case __KER_NSK_TRACE:
        return k_trace(current, a0, a1, a2, a3);
#endif
    default:
        return -ENOSYS;
    }
}

#ifndef NSK_RV32
static const char *ec_name(unsigned ec)
{
    switch (ec) {
    case 0x00: return "unknown/undefined instruction";
    case 0x07: return "FP/SIMD access trapped";
    case 0x15: return "SVC";
    case 0x18: return "MSR/MRS trapped";
    case 0x20: case 0x21: return "instruction abort";
    case 0x22: return "PC alignment fault";
    case 0x24: case 0x25: return "data abort";
    case 0x26: return "SP alignment fault";
    case 0x3c: return "BRK";
    default:   return "?";
    }
}

/* Registers and a call chain for a crash report. The chain follows the
 * frame pointers (x29), which every build keeps. */
static void crash_report(struct frame *f)
{
    struct thread *t = current;
    uint64_t chain[12], fp = f->x[29];
    int n = 0;

    for (int i = 0; i < 30; i += 3)
        kprintf("***   x%-2d %016lx  x%-2d %016lx  x%-2d %016lx\n", i, f->x[i], i + 1, f->x[i + 1],
                i + 2, f->x[i + 2]);
    kprintf("***   lr  %016lx  sp  %016lx  pc  %016lx  pstate %lx\n", f->x[30], f->sp_el0, f->elr,
            f->spsr);

    chain[n++] = f->elr;
    chain[n++] = f->x[30];
    while (n < 12 && fp && !(fp & 15)) {            /* a frame record is { caller's fp, lr } */
        uint64_t rec[2];
        if (t->proc) {
            if (xcopy(0, rec, t, (const void *)fp, sizeof(rec)))
                break;
        } else if (t->stack_base && fp >= (uint64_t)t->stack_base &&
                   fp + 16 <= (uint64_t)t->stack_base + t->stack_size) {
            memcpy(rec, (const void *)fp, sizeof(rec));
        } else {
            break;
        }
        if (rec[1] && rec[1] != chain[n - 1])
            chain[n++] = rec[1];
        if (rec[0] <= fp)
            break;                                  /* frames only go up the stack */
        fp = rec[0];
    }
    kprintf("*** call chain (pc, lr, then callers):");
    for (int i = 0; i < n; i++)
        kprintf(" %lx", chain[i]);
    kprintf("\n*** decode with: llvm-addr2line -fpe %s/%s%s", BUILD_DIR,
            t->proc ? "user/" : "", t->proc ? t->proc->name : "nsk.elf");
    for (int i = 0; i < n; i++)
        kprintf(" %lx", chain[i]);
    kprintf("\n");
}

/* The self tests cause a few faults on purpose and say how many here, so
 * that those are reported in two lines instead of a full register dump. */
_Atomic int fault_expected;

static void fault(struct frame *f, const char *what)
{
    uint64_t esr, far;
    __asm__ volatile("mrs %0, esr_el1; mrs %1, far_el1" : "=r"(esr), "=r"(far));
    struct process *dp = current->proc;
    unsigned dec = (unsigned)(esr >> 26);
    if (dp && dp->debugger && (dec == 0x3c || dec == 0x32)) {   /* breakpoint, or a step done */
        current->step = 0;
        proc_stop(dp, current->tid, 5, f->elr);
        debug_pulse(dp->debugger, NSK_PULSE_STOPPED, dp->pid);
        return;
    }
    kprintf("\n*** %s in thread %d (%s", what, current->tid, current->name);
    if (current->proc)
        kprintf(", pid %d, EL0", current->proc->pid);
    kprintf("): ESR=%lx (%s) ELR=%lx FAR=%lx\n", esr, ec_name((unsigned)(esr >> 26)), f->elr, far);
    unsigned ec = (unsigned)(esr >> 26);
    if (ec == 0x24 || ec == 0x25) {
        int wr = (int)(esr >> 6) & 1;
        if (current->proc && far >= USER_LIMIT)
            kprintf("*** %s kernel memory from EL0\n", wr ? "write to" : "read from");
        else if (current->guard && far >= (uint64_t)current->guard &&
            far < (uint64_t)current->guard + PAGE_SIZE)
            kprintf("*** stack overflow: guard page under the %lu byte stack\n", current->stack_size);
        else if (far < PAGE_SIZE)
            kprintf("*** null pointer %s\n", wr ? "write" : "read");
        else
            kprintf("*** %s %s\n", wr ? "write to" : "read from",
                    (esr & 0x3c) == 0x0c ? "read-only memory" : "unmapped memory");
    }
    int expected = fault_expected > 0;
    if (expected) {
        fault_expected--;
        kprintf("*** (expected, caused on purpose: no register dump)\n");
    } else {
        crash_report(f);
    }
    /* A debugger, or else the dumper, gets the process as it is. It ends it
     * when it is done. */
    int watcher = !dp || expected ? 0 : dp->debugger ? dp->debugger :
                  dp->pid != dumper_pid ? dumper_coid : 0;
    if (watcher && chan_by_coid(watcher)) {
        int sig = dec == 0x20 || dec == 0x21 || dec == 0x24 || dec == 0x25 ? 11 :
                  dec == 0x00 || dec == 0x0e ? 4 : dec == 0x3c ? 5 : 7;
        kprintf("*** process %d stopped for the %s\n", dp->pid, dp->debugger ? "debugger" : "dumper");
        current->step = 0;
        proc_stop(dp, current->tid, sig, dec == 0x24 || dec == 0x25 ? far : f->elr);
        debug_pulse(watcher, NSK_PULSE_STOPPED, dp->pid);
        return;
    }
    if (current->proc) {                        /* as in QNX: a fault ends the process */
        kprintf("*** process %d killed (%d thread%s)\n", current->proc->pid,
                current->proc->nthreads, current->proc->nthreads == 1 ? "" : "s");
        kill_process(current->proc);
    } else {
        kprintf("*** thread killed\n");
        thread_kill(current);
    }
}

/* A thread without an FP context touched an FP/SIMD register. */
static void fp_trap(struct frame *f)
{
    if (FP_STRICT || !current) {
        fault(f, "FP/SIMD use in a general-registers-only thread");
        return;
    }
    struct fpctx *fp = kmalloc(sizeof(*fp));
    if (!fp) {
        fault(f, "out of memory for an FP context");
        return;
    }
    memset(fp, 0, sizeof(*fp));
    current->fp = fp;           /* arch_switch loads it; the instruction is retried */
}

/* Common entry and exit of every exception. */
static void enter(struct frame *f, int svc)
{
    const uint64_t asked = TRACE_ON ? timer_count() : 0;
    (void)asked;
    unsigned ticket = __atomic_fetch_add(&next_ticket, 1, __ATOMIC_RELAXED);
    struct cpu *cpu = this_cpu();
    while (__atomic_load_n(&serving, __ATOMIC_ACQUIRE) != ticket) {
        if (__atomic_load_n(&cpu->quiesce, __ATOMIC_ACQUIRE)) {
            /* The lock holder will detach this thread. When a debugger
             * resumes it, retry an SVC that never reached the dispatcher. */
            if (svc == 1) f->elr -= 4;
            save_registers(cpu->running);
            cpu->fp_loaded = 0;
            mmu_user_switch(0);
            __atomic_store_n(&cpu->quiesce, 0, __ATOMIC_RELEASE);
            __asm__ volatile("dsb ish; sev" ::: "memory");
        }
        __asm__ volatile("wfe");
    }
    TRACE(TRACE_KERNEL_LOCK, cpu->running, asked ? timer_count() - asked : 0,
          svc == 1 ? 1 + f->x[8] : svc ? 0xffff : 0, 0);
}

#endif
static struct frame *leave(void)
{
    struct thread *c = current;
    if (c && c->state != STATE_DEAD && c->stack_base &&      /* kernel threads only */
#ifdef NSK_RV32
        c->state != STATE_ZOMBIE && c->state != STATE_STOPPED &&
#endif
        (c->ctx->sp_el0 < (uint64_t)c->stack_base + 16 ||
         *(uint64_t *)c->stack_base != STACK_MAGIC)) {
        kprintf("\n*** stack overflow in thread %d (%s), %lu byte stack\n*** thread killed\n",
                c->tid, c->name, c->stack_size);
#ifdef NSK_RV32
        struct process *p = c->proc;
        if (p && p->debugger && (!p->stopped || p->only)) {
            proc_stop(p, c->tid, 11, c->ctx->sp_el0);
            debug_pulse(p->debugger, NSK_PULSE_STOPPED, p->pid);
        } else if (p && !p->debugger) {
            p->exit_signal = 11;
            kill_process(p);
        } else if (!p)
#endif
        thread_kill(c);
    }
    reschedule();
    if (c != current) {
        if (c && c->state != STATE_READY && c->state != STATE_RUNNING)
            TRACE(TRACE_THREAD_BLOCKED, c, c->state, 0, 0);
        TRACE(TRACE_THREAD_RUNNING, current, c ? c->tid : 0, c && c->proc ? c->proc->pid : 0, 0);
    }
    arch_switch(c);
    if (!this_cpu()->quiet)
        notify_peers();
#ifndef NSK_RV32
    /* Single-step for a debugger: MDSCR_EL1.SS, with the PSTATE.SS that
     * NSK_DBG_CONT put in the saved state, makes the thread take a debug
     * exception after one instruction. */
    if (current->step != this_cpu()->stepping) {
        uint64_t md;
        this_cpu()->stepping = current->step;
        __asm__ volatile("mrs %0, mdscr_el1" : "=r"(md));
        md = current->step ? md | 1 : md & ~1UL;
        __asm__ volatile("msr mdscr_el1, %0; isb" :: "r"(md));
    }
#endif
    struct frame *next = current->ctx;
    TRACE(TRACE_KERNEL_UNLOCK, current, 0, 0, 0);
    kernel_unlock();
    return next;
}

#ifdef NSK_RV32
/* An exception in a program: tell its debugger, or end it. */
static void rv_fault(struct frame *f, uint32_t cause)
{
    static const char *const what[] = {
        "misaligned jump", "instruction access fault", "illegal instruction", "breakpoint",
        "misaligned load", "load access fault", "misaligned store", "store access fault",
    };
    struct process *p = current->proc;
    unsigned code = cause & 0xfff;
    int sig = code == 3 ? 5 : code == 2 ? 4 : code < 8 && !(code & 1) ? 7 : 11;
    uint32_t addr;
    __asm__ volatile("csrr %0, mtval" : "=r"(addr));
    if (code != 3 || !p->debugger)
        kprintf("\n*** %s in thread %d (%s): pc %08x ra %08x address %08x\n",
                code < 8 ? what[code] : "fault", current->tid, current->name, f->elr,
                (uint32_t)f->x[30], addr);
    if (p->debugger) {
        rv_debug_stopped();                     /* an instruction trace ends here: see src/rv32/tracecmd.c */
        proc_stop(p, current->tid, sig, f->elr);
        debug_pulse(p->debugger, NSK_PULSE_STOPPED, p->pid);
    } else {
        p->exit_signal = sig;
        kill_process(p);
    }
}

struct frame *rv_trap(struct frame *f, uint32_t cause)
{
    /* As kernel_lock(). The registers are saved, so the lock holder may
     * take this thread off the CPU meanwhile: see quiesce_process(). */
    unsigned ticket = __atomic_fetch_add(&next_ticket, 1, __ATOMIC_RELAXED);
    struct cpu *cpu = this_cpu();
    while (__atomic_load_n(&serving, __ATOMIC_ACQUIRE) != ticket)
        if (__atomic_load_n(&cpu->quiesce, __ATOMIC_ACQUIRE)) {
            if (cpu->running->fp)
                rv_fp_save(cpu->running->fp);
            __atomic_store_n(&cpu->quiesce, 0, __ATOMIC_RELEASE);
        }
    if (rv_trig_seen[cpu - cpus] != rv_trig_wanted)
        rv_trig_load();                 /* the debug server has changed the CPU's triggers */
    if (!current && !(cause >> 31))
        return leave();                 /* it repeats the instruction when it runs again */
    /* CLIC also encodes the previous privilege and interrupt level in mcause. */
    if ((cause & 0x80000fff) == 11) {          /* ECALL from machine mode */
        f->elr += 4;
        struct thread *t = current;
        unsigned call = f->x[7];
        f->x[0] = kernel_call(f);
        if (t->tmo_flags && call != __KER_TIMER_TIMEOUT)
            timeout_after_call(t);
    } else if ((cause >> 31) && (cause & 0xfff) == TIMER_IRQ) {
        tick();
    } else if ((cause & 0x80000fff) == (0x80000000u | IPI_IRQ)) {
        rv_ack_ipi();
    } else {
        int irq = (cause >> 31) ? rv_mask_irq(cause & 0xfff) : 0;
        if (irq < 0)
            return leave();             /* detached while the interrupt was pending */
        if (irq) {
            if (irq_pulse(irq) == -EAGAIN && !irq_unsent[irq])
                irq_unsent[irq] = 1, irq_unsent_n++;
            return leave();
        }
        if (cause >> 31) {
            /* An interrupt nobody attached. rv_mask_irq() has turned it off on this hart where it can.
             * It is not a fault of the thread that happens to run: that one goes on. */
            kprintf("unexpected interrupt %u on CPU %u\n", (unsigned)(cause & 0xfff), cpu_id());
            return leave();
        }
        if (current && current->proc) {
            if ((cause & 0xfff) != 3 || !rv_debug_trap(f))      /* a trace trigger is no fault */
                rv_fault(f, cause);
            return leave();
        }
        kprintf("trap %08x pc %08x\n", cause, f->elr);
        for (;;) __asm__ volatile("wfi");
    }
    return leave();
}

#else
struct frame *exc_sync(struct frame *f)
{
    uint64_t esr;
    __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
    unsigned ec = (unsigned)(esr >> 26);
    enter(f, ec == 0x15 ? 1 : 2);
    if (!current) return leave();
    if (ec == 0x15) {
        struct thread *t = current;
        uint64_t call = f->x[8];
        f->x[0] = (uint64_t)kernel_call(f);
        if (t->tmo_flags && call != __KER_TIMER_TIMEOUT)
            timeout_after_call(t);              /* TimerTimeout: armed with the blocking, in here */
    }
    else if (ec == 0x07)
        fp_trap(f);
    else
        fault(f, "exception");
    return leave();
}

struct frame *exc_irq(struct frame *f)
{
    enter(f, 0);
    for (;;) {
        uint32_t iar = gic_ack();
        uint32_t id = iar & 0x3ff;
        if (id >= 1020)
            break;
        TRACE(TRACE_IRQ_ENTER, current, id, 0, 0);
        if (id == TIMER_IRQ) {
            tick();
        } else if (id == RESCHED_SGI) {
            /* leave() rechecks the shared ready queue. */
        } else if (id < MAX_IRQS && irq_events[id].sigev_notify == SIGEV_PULSE) {
            gic_disable((int)id);               /* driver unmasks when done */
            if (irq_pulse((int)id) == -EAGAIN && !irq_unsent[id])
                irq_unsent[id] = 1, irq_unsent_n++;     /* queue full: tick() tries again */
        } else {
            kprintf("spurious irq %u, disabling\n", id);
            gic_disable((int)id);
        }
        gic_eoi(iar);
        TRACE(TRACE_IRQ_EXIT, current, id, 0, 0);
    }
    return leave();
}

struct frame *exc_bad(struct frame *f)
{
    enter(f, 0);
    if (current) fault(f, "unhandled exception vector");
    return leave();
}

/* An exception while the kernel itself was running (EL1h): a kernel bug. */
void exc_kernel(struct frame *f)
{
    uint64_t esr, far;
    __asm__ volatile("mrs %0, esr_el1; mrs %1, far_el1" : "=r"(esr), "=r"(far));
    kprintf("\n*** KERNEL FAULT: ESR=%lx (%s) ELR=%lx FAR=%lx, current thread %d\n*** halted\n",
            esr, ec_name((unsigned)(esr >> 26)), f->elr, far, current ? current->tid : 0);
}

#endif

/* ---------------------------------------------------------------- startup */
static void *idle_main(void *arg)
{
    (void)arg;
    for (;;)
        __asm__ volatile("wfi");
}

void kernel_init(void)
{
    kmalloc_init();
    struct _thread_attr a = { 0 };
    a.__stacksize = MIN_STACK;
    for (unsigned i = 0; i < MAX_CPUS; i++) {
        if (!(online_cpus & (1u << i))) continue;
        int tid = kthread_create(idle_main, 0, &a, 0, SCHED_FIFO, "idle");
        if (tid < 0) {
            kprintf("cannot allocate idle thread for CPU %u\n", i);
            for (;;) __asm__ volatile("wfi");
        }
        threads[tid - 1].runmask = 1u << i;
    }
}

void kernel_start(void)
{
    exc_return(leave());
}
