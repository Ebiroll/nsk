/*
 * trace: the kernel's event trace (nsktrace.h) from the shell.
 *
 *     trace run [--alone] [--tail] [--io] <program> [<arguments>]
 *     trace view [--from <ms>] [--ms <n>] [--cpus] [<program>]
 *     trace start | stop | status
 *     trace live [--ms <window>] [--frames <n>] [--cols <n>] [<program>]
 *     trace trigger <event> [<value> | '>=<value>'] [--after <records>]
 *     trace snap [--ms <window>] [--wait <seconds>] [--text]
 *     trace list [<n>]
 *     trace dump <file>
 *     trace serve [<port>]
 *
 * "live" draws what the CPUs did in the last moments, again and again,
 * with the kitty graphics protocol: a row for each CPU, time from left to
 * right, a colour for each thread; above it marks for interrupts, below
 * it how much of the time the CPU held the kernel lock (red) or waited
 * for it (magenta). Under the picture: the threads that ran most.
 *
 * "trigger" lets the kernel stop the tracing some records after an event,
 * "snap" waits for that and draws the moment, the trigger a white line.
 *
 * "serve" hands the records to tools/nsktrace.py on a PC, which makes a
 * file for Perfetto of them; "dump" writes the same to a file.
 */
#ifdef __USAGE
%C - the kernel's event trace: scheduling, messages, interrupts, the kernel lock

%C run [--alone] [--tail] [--io] [--wait <s>] <program> [<arguments>]
                            start the program and record it, and only it, from its first
                            instruction to its end: its threads, the programs it starts and
                            the servers it sends messages to (--alone: not those). Then a
                            picture with a row for each thread. If a ring fills first, the
                            beginning is kept (--tail: the end). --io: with I/O privilege
%C view [--from <ms>] [--ms <n>] [--cpus] [<program>]
                            what was recorded, again; a part of it to look closer: <n> ms
                            from <ms> after the beginning. --cpus: a row for each CPU.
                            <program>: only its threads and its servers
%C start [<event> ...]      start recording (all events, or only those named)
%C stop
%C status
%C live [--ms <n>] [--frames <n>] [--cols <n>] [<program>]
                            a moving picture of the last <n> ms (default 200) on each CPU;
                            with a program: a row for each of its threads and its servers
%C trigger <event> [<value> | '>=<value>'] [--after <n>]
                            stop <n> records (default 2000) after that event; with a value:
                            only when the event's first number is (at least) that
%C snap [--ms <n>] [--wait <seconds>] [--text]
                            wait for the trigger, then draw <n> ms around it
%C list [<n>]               the newest <n> records (default 40) as text
%C dump <file>              the records, for tools/nsktrace.py
%C serve [<port>]           the same over TCP (default port 5152), for
                            tools/nsktrace.py <board> -o trace.json
Events: ready running blocked send receive reply irq irqexit mutex prio klock kunlock pulse user.
Examples: trace trigger irq 142      trace trigger klock '>=2400' (waited 100 us at 24 MHz)
The pictures need a terminal with the kitty graphics protocol.
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <nsk.h>
#include "neutrino.h"
#include "nskinfo.h"
#include "nsktrace.h"

#define MAXCPU  8
#define PW      640                     /* the picture */
#define ROWH    40                      /* a CPU: 6 interrupts, 26 threads, 6 kernel, 2 free */
#define LINES   8                       /* of text under it */
#define NTHREADS 256

static const char *const event_names[TRACE_NEVENTS] = {
    "ready", "running", "blocked", "send", "receive", "reply", "irq", "irqexit", "mutex", "prio",
    "klock", "kunlock", "pulse", "user", "userstr",
};

static struct nsk_trace_status st;
static struct trace_record *recs[MAXCPU];
static long nrec[MAXCPU];
static unsigned cpus;
static struct { int tid, pid; char name[16]; } threads[NTHREADS];
static int nthreads;

static int status(void)
{
    long r = nsk_trace(NSK_TRACE_STATUS, (long)&st, 0, 0);
    if (r) {
        printf("trace: this kernel has no event trace (it was built with TRACE=0)\n");
        return -1;
    }
    cpus = st.cpus < MAXCPU ? st.cpus : MAXCPU;
    return 0;
}

/* Who the threads are: those that ran while tracing, from the kernel's
 * list (they may have ended since), then the threads there are now. */
static void read_threads(void)
{
    static struct nsk_trace_name names[NSK_TRACE_NAMES];
    struct nsk_sys_info sys;
    nthreads = 0;
    if (nsk_trace(NSK_TRACE_GET_NAMES, (long)names, 0, 0) == 0)
        for (int i = 0; i < NSK_TRACE_NAMES && nthreads < NTHREADS; i++)
            if (names[i].name[0]) {
                threads[nthreads].tid = (int)names[i].tid;
                threads[nthreads].pid = (int)names[i].pid;
                memcpy(threads[nthreads].name, names[i].name, 16);
                threads[nthreads++].name[15] = 0;
            }
    const int traced = nthreads;
    if (nsk_info(NSK_INFO_SYS, 0, &sys))
        return;
    for (int i = 0; i < sys.max_threads && nthreads < NTHREADS; i++) {
        struct nsk_thread_info t;
        int known = 0;
        if (nsk_info(NSK_INFO_THREAD, i, &t))
            continue;
        for (int k = 0; k < traced && !known; k++)
            known = threads[k].tid == t.tid;
        if (known)
            continue;
        threads[nthreads].tid = t.tid;
        threads[nthreads].pid = t.pid;
        memcpy(threads[nthreads].name, t.name, 16);
        threads[nthreads].name[15] = 0;
        nthreads++;
    }
}

static const char *thread_name(unsigned tid)
{
    static char number[16];
    for (int i = 0; i < nthreads; i++)
        if (threads[i].tid == (int)tid)
            return threads[i].name;
    snprintf(number, sizeof(number), "thread %u", tid);
    return number;
}

/* The newest `most` records of every ring. */
static int read_rings(long most)
{
    for (unsigned c = 0; c < cpus; c++) {
        if (!recs[c])
            recs[c] = malloc(sizeof(struct trace_record) * st.entries);
        if (!recs[c]) {
            printf("trace: no memory\n");
            return -1;
        }
        nrec[c] = nsk_trace(NSK_TRACE_READ, (long)c, (long)recs[c], most > (long)st.entries ? (long)st.entries : most);
        if (nrec[c] < 0)
            nrec[c] = 0;
    }
    return 0;
}

static uint64_t us_of(uint64_t counts)
{
    return st.freq ? counts * 1000000 / st.freq : 0;
}

/* ---- the records for a PC ----
 *
 * "NSKTRACE", then little endian: u32 version (1), u32 CPUs, u64 timer
 * counts a second, u32 bytes a record, u32 threads, u64 trigger time (0:
 * none), u32 1 + trigger event, u32 trigger CPU, u64 the counter at the
 * dump. Then for each thread u32 tid, u32 pid, 16 bytes of name; then for
 * each CPU u32 records, u32 1 if older ones were overwritten, and the
 * records, oldest first. */
static int put(int fd, int is_socket, const void *data, size_t size)
{
    const char *p = data;
    while (size) {
        long r = is_socket ? send(fd, p, size > 16384 ? 16384 : size, 0) : write(fd, p, size > 16384 ? 16384 : size);
        if (r <= 0)
            return -1;
        p += r;
        size -= (size_t)r;
    }
    return 0;
}

static int dump_to(int fd, int is_socket)
{
    if (status() || read_rings(st.entries))
        return -1;
    read_threads();
    struct {
        char magic[8];
        uint32_t version, cpus;
        uint64_t freq;
        uint32_t record_bytes, threads;
        uint64_t trigger_time;
        uint32_t trigger_event, trigger_cpu;
        uint64_t now;
    } h;
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, "NSKTRACE", 8);
    h.version = 1, h.cpus = cpus, h.freq = st.freq;
    h.record_bytes = sizeof(struct trace_record), h.threads = (uint32_t)nthreads;
    h.trigger_time = st.trigger_time, h.trigger_event = st.trigger_event, h.trigger_cpu = st.trigger_cpu;
    h.now = st.now;
    int bad = put(fd, is_socket, &h, sizeof(h));
    for (int i = 0; i < nthreads && !bad; i++) {
        struct { uint32_t tid, pid; char name[16]; } t;
        t.tid = (uint32_t)threads[i].tid, t.pid = (uint32_t)threads[i].pid;
        memcpy(t.name, threads[i].name, 16);
        bad = put(fd, is_socket, &t, sizeof(t));
    }
    for (unsigned c = 0; c < cpus && !bad; c++) {
        uint32_t count[2] = { (uint32_t)nrec[c], st.logged[c] > st.entries };      /* 1: older records were overwritten */
        bad = put(fd, is_socket, count, sizeof(count)) ||
              put(fd, is_socket, recs[c], sizeof(struct trace_record) * (size_t)nrec[c]);
    }
    return bad;
}

static int serve(int port)
{
    struct sockaddr_in any;
    memset(&any, 0, sizeof(any));
    any.sin_family = AF_INET;
    any.sin_port = htons((uint16_t)port);
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (status())
        return 1;
    if (l < 0 || bind(l, (struct sockaddr *)&any, sizeof(any)) < 0 || listen(l, 1) < 0) {
        printf("trace: cannot listen on port %d (error %d)\n", port, errno);
        return 1;
    }
    printf("trace: records for tools/nsktrace.py on TCP port %d\n", port);
    for (;;) {
        int c = accept(l, 0, 0);
        if (c < 0)
            continue;
        /* One line says what is wanted: "dump" (what the rings hold now, a
         * snapshot for instance) or "capture <ms>" (trace that long first). */
        char line[64];
        size_t n = 0;
        while (n < sizeof(line) - 1) {
            long r = recv(c, line + n, 1, 0);
            if (r <= 0 || line[n] == '\n')
                break;
            n++;
        }
        line[n] = 0;
        if (!strncmp(line, "capture", 7)) {
            long ms = atol(line + 7);
            ms = ms < 1 ? 1000 : ms > 60000 ? 60000 : ms;
            nsk_trace(NSK_TRACE_START, 0, 0, 0);
            usleep((unsigned long)ms * 1000);
            nsk_trace(NSK_TRACE_STOP, 0, 0, 0);
        }
        dump_to(c, 1);
        close(c);
    }
}

/* ---- text ---- */

static const char *const state_names[] = {
    "DEAD", "RUNNING", "READY", "SEND", "REPLY", "RECEIVE", "NANOSLEEP", "JOIN", "ZOMBIE", "MUTEX", "CONDVAR", "SEM",
    "STOPPED",
};

/* The text of a TRACE_USER_STRING event, joined from its parts: a part
 * adds its 8 bytes to its thread's text, the last one returns all of it. */
static struct { uint32_t tid, code; char text[NSK_TRACE_STRING_MAX + 1]; } user_texts[8];

static const char *user_text(const struct trace_record *r)
{
    unsigned i = r->tid % 8;
    if (NSK_TRACE_USER_PART(r->a) == 0 || user_texts[i].tid != r->tid || user_texts[i].code != NSK_TRACE_USER_CODE(r->a))
        memset(&user_texts[i], 0, sizeof(user_texts[i])), user_texts[i].tid = r->tid, user_texts[i].code = NSK_TRACE_USER_CODE(r->a);
    const unsigned at = 8 * NSK_TRACE_USER_PART(r->a);
    if (at + 8 <= NSK_TRACE_STRING_MAX) {
        memcpy(user_texts[i].text + at, &r->b, 4);
        memcpy(user_texts[i].text + at + 4, &r->c, 4);
    }
    return user_texts[i].text;
}

static void describe(const struct trace_record *r, uint64_t zero, char *out, size_t size)
{
    char what[NSK_TRACE_STRING_MAX + 40];
    switch (r->event) {
    case TRACE_THREAD_READY:
        snprintf(what, sizeof(what), "ready (%s)", r->b == 1 ? "handed the CPU" : r->b == 2 ? "preempted" : "queued");
        break;
    case TRACE_THREAD_RUNNING:
        snprintf(what, sizeof(what), r->c == NSK_TRACE_UNSEEN ? "takes the CPU from thread %u (not followed)" : "runs, after thread %u", r->a);
        break;
    case TRACE_THREAD_BLOCKED:
        if (r->a == NSK_TRACE_UNSEEN)
            snprintf(what, sizeof(what), "has replied: not followed from here");
        else
        snprintf(what, sizeof(what), "blocks: %s", r->a < sizeof(state_names) / sizeof(state_names[0]) ? state_names[r->a] : "?");
        break;
    case TRACE_MSG_SEND:        snprintf(what, sizeof(what), "MsgSend, channel %u, %u bytes, to pid %u", r->a, r->b, r->c); break;
    case TRACE_MSG_RECEIVE:     snprintf(what, sizeof(what), "receives from thread %u (pid %u)", r->a, r->b); break;
    case TRACE_MSG_REPLY:       snprintf(what, sizeof(what), "MsgReply to thread %u (pid %u)", r->a, r->b); break;
    case TRACE_IRQ_ENTER:       snprintf(what, sizeof(what), "interrupt %u", r->a); break;
    case TRACE_IRQ_EXIT:        snprintf(what, sizeof(what), "interrupt %u done", r->a); break;
    case TRACE_MUTEX_LOCK:
        snprintf(what, sizeof(what), "waits for mutex %x held by thread %u (priority %u)", r->a, r->b, r->c);
        break;
    case TRACE_PRIORITY_CHANGE: snprintf(what, sizeof(what), "priority %u -> %u", r->a, r->b); break;
    case TRACE_KERNEL_LOCK:
        if (r->b == 0)
            snprintf(what, sizeof(what), "kernel entered (interrupt), waited %lu us", (unsigned long)us_of(r->a));
        else if (r->b == 0xffff)
            snprintf(what, sizeof(what), "kernel entered (fault), waited %lu us", (unsigned long)us_of(r->a));
        else
            snprintf(what, sizeof(what), "kernel entered (call %u), waited %lu us", r->b - 1, (unsigned long)us_of(r->a));
        break;
    case TRACE_KERNEL_UNLOCK:   snprintf(what, sizeof(what), "kernel left"); break;
    case TRACE_MSG_PULSE:       snprintf(what, sizeof(what), "pulse to channel %u, code %d, value %d", r->a, (int)r->b, (int)r->c); break;
    case TRACE_USER:            snprintf(what, sizeof(what), "user %u: %u %u", r->a, r->b, r->c); break;
    case TRACE_USER_STRING:     snprintf(what, sizeof(what), "user %u: \"%s\"", NSK_TRACE_USER_CODE(r->a), user_text(r)); break;
    default:                    snprintf(what, sizeof(what), "event %u: %u %u %u", r->event, r->a, r->b, r->c);
    }
    const int64_t us = r->time >= zero ? (int64_t)us_of(r->time - zero) : -(int64_t)us_of(zero - r->time);
    snprintf(out, size, "%s%7ld.%03ld ms  cpu%u  %-12.12s %3u/%-3u p%-3u %s", us < 0 ? "-" : "+",
             (long)((us < 0 ? -us : us) / 1000), (long)((us < 0 ? -us : us) % 1000), r->cpu, thread_name(r->tid),
             r->pid, r->tid, r->prio, what);
}

/* The records of all CPUs in the order they happened, the newest `count`
 * (or, with a centre, those around that time). */
static void list(long count, uint64_t centre)
{
    long at[MAXCPU], total = 0, skip;
    for (unsigned c = 0; c < cpus; c++)
        at[c] = 0, total += nrec[c];
    uint64_t zero = centre;
    if (centre) {                               /* count / 2 before the centre */
        long before = 0;
        for (unsigned c = 0; c < cpus; c++)
            for (long i = 0; i < nrec[c]; i++)
                before += recs[c][i].time < centre;
        skip = before - count / 2;
    } else {
        skip = total - count;
    }
    if (skip < 0)
        skip = 0;
    for (long k = 0; k < skip + count; k++) {
        int best = -1;
        for (unsigned c = 0; c < cpus; c++)
            if (at[c] < nrec[c] && (best < 0 || recs[c][at[c]].time < recs[best][at[best]].time))
                best = (int)c;
        if (best < 0)
            break;
        const struct trace_record *r = &recs[best][at[best]++];
        if (!zero)
            zero = r->time;
        if (r->event == TRACE_USER_STRING && !(r->a & NSK_TRACE_STRING_LAST)) {
            user_text(r);                       /* a part: printed with the last one */
            continue;
        }
        if (k >= skip) {
            char line[256];
            describe(r, zero, line, sizeof(line));
            printf("%s%s\n", line, centre && r->time == centre && r->event + 1 == st.trigger_event ? "   <== trigger" : "");
        }
    }
}

/* While a process is followed: a record that names a thread nothing else is recorded of. */
#define UNSEEN(r) (((r)->event == TRACE_THREAD_RUNNING || (r)->event == TRACE_KERNEL_UNLOCK || \
                    (r)->event == TRACE_IRQ_ENTER || (r)->event == TRACE_IRQ_EXIT) && (r)->c == NSK_TRACE_UNSEEN)

/* ---- the picture ---- */

static uint8_t *pic;
static int pic_h;

static void write_all(const char *buf, size_t size)
{
    while (size) {
        long r = write(1, buf, size > 4096 ? 4096 : size);
        if (r <= 0)
            return;
        buf += r;
        size -= (size_t)r;
    }
}

static void send_picture(int cols, int rows)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static char *out;
    const size_t total = (size_t)PW * (size_t)pic_h * 3;
    if (!out)
        out = malloc(total * 4 / 3 + total / 64 + 4096);
    if (!out)
        return;
    size_t n = 0;
    for (size_t at = 0; at < total; at += 3072) {
        const size_t len = total - at > 3072 ? 3072 : total - at;
        const int more = at + len < total;
        if (!at)
            n += (size_t)snprintf(out + n, 128, "\033_Ga=T,f=24,s=%d,v=%d,i=2,p=1,c=%d,r=%d,C=1,q=2,m=%d;", PW, pic_h,
                                  cols, rows, more);
        else
            n += (size_t)snprintf(out + n, 32, "\033_Gm=%d;", more);
        for (size_t i = 0; i < len; i += 3) {
            const uint8_t *p = pic + at + i;
            const unsigned v = (unsigned)p[0] << 16 | (unsigned)p[1] << 8 | p[2];
            out[n++] = b64[v >> 18];
            out[n++] = b64[(v >> 12) & 63];
            out[n++] = b64[(v >> 6) & 63];
            out[n++] = b64[v & 63];
        }
        out[n++] = '\033';
        out[n++] = '\\';
    }
    write_all(out, n);
}

/* A colour for a thread: the same thread, the same colour. */
static void colour_of(unsigned tid, uint8_t rgb[3])
{
    const unsigned h = (tid * 0x9e3779b1u) >> 16;                      /* 0 .. 65535 around the circle */
    const unsigned sector = h * 6 >> 16, f = (h * 6 & 0xffff) >> 8;     /* f: 0 .. 255 */
    const unsigned v = 255, p = 70, q = v - (v - p) * f / 255, t = p + (v - p) * f / 255;
    const unsigned table[6][3] = { { v, t, p }, { q, v, p }, { p, v, t }, { p, q, v }, { t, p, v }, { v, p, q } };
    for (int i = 0; i < 3; i++)
        rgb[i] = (uint8_t)table[sector % 6][i];
}

static int is_idle(unsigned tid)
{
    return !strncmp(thread_name(tid), "idle", 4);
}

static struct usage { unsigned tid, pid; uint64_t counts; unsigned switches; } usage[NTHREADS];
static int nusage;

static struct usage *usage_of(unsigned tid, unsigned pid)
{
    for (int i = 0; i < nusage; i++)
        if (usage[i].tid == tid)
            return &usage[i];
    if (nusage == NTHREADS)
        return &usage[NTHREADS - 1];
    usage[nusage].tid = tid, usage[nusage].pid = pid, usage[nusage].counts = 0, usage[nusage].switches = 0;
    return &usage[nusage++];
}

static void fill(int row, int y0, int y1, uint64_t w0, uint64_t w1, uint64_t t0, uint64_t t1, const uint8_t rgb[3])
{
    if (t1 <= w0 || t0 >= w1 || t1 <= t0)
        return;
    t0 = t0 < w0 ? w0 : t0;
    t1 = t1 > w1 ? w1 : t1;
    int x0 = (int)((t0 - w0) * PW / (w1 - w0)), x1 = (int)((t1 - w0) * PW / (w1 - w0));
    if (x1 <= x0)
        x1 = x0 + 1;
    for (int y = row * ROWH + y0; y < row * ROWH + y1; y++)
        for (int x = x0; x < x1 && x < PW; x++)
            memcpy(pic + 3 * ((size_t)y * PW + (size_t)x), rgb, 3);
}

/* Draw [w0, w1) of the records read, and fill `lines`. mark: a time to
 * draw a white line at, or 0. */
static void draw(uint64_t w0, uint64_t w1, uint64_t mark, char lines[LINES][200])
{
    static const uint8_t dark[3] = { 38, 38, 44 }, unknown[3] = { 0, 0, 0 }, white[3] = { 255, 255, 255 };
    static uint32_t held[PW], waited[PW], irqs[PW], ticks[PW];
    const uint64_t span = w1 - w0;
    uint64_t busy[MAXCPU] = { 0 }, worst_wait = 0, events = 0, switches = 0, interrupts = 0;
    memset(pic, 16, (size_t)PW * (size_t)pic_h * 3);
    nusage = 0;
    for (unsigned c = 0; c < cpus; c++) {
        long run_tid = -1;
        unsigned run_pid = 0;
        uint64_t run_from = w0, lock_at = 0;
        memset(held, 0, sizeof(held)), memset(waited, 0, sizeof(waited));
        memset(irqs, 0, sizeof(irqs)), memset(ticks, 0, sizeof(ticks));
        for (long i = 0; i <= nrec[c]; i++) {
            const struct trace_record *r = i < nrec[c] ? &recs[c][i] : 0;
            const uint64_t t = r ? r->time : w1;
            const int inside = r && t >= w0 && t < w1;
            events += (unsigned)inside;
            const int unseen = r && r->event == TRACE_THREAD_BLOCKED && r->a == NSK_TRACE_UNSEEN;
            if (!r || r->event == TRACE_THREAD_RUNNING || unseen) {
                if (run_tid >= 0 && t > w0 && run_from < w1) {         /* what ran until now */
                    uint8_t rgb[3];
                    const int idle = is_idle((unsigned)run_tid);
                    colour_of((unsigned)run_tid, rgb);
                    fill((int)c, 7, 33, w0, w1, run_from, t, idle ? dark : rgb);
                    const uint64_t a = run_from < w0 ? w0 : run_from, b = t > w1 ? w1 : t;
                    if (b > a) {
                        struct usage *u = usage_of((unsigned)run_tid, run_pid);
                        u->counts += b - a;
                        u->switches++;
                        if (!idle)
                            busy[c] += b - a;
                    }
                } else if (run_tid == -1 && r && t > w0) {
                    fill((int)c, 7, 33, w0, w1, w0, t, unknown);
                }
                if (r) {
                    run_tid = unseen || r->c == NSK_TRACE_UNSEEN ? -2 : (long)r->tid, run_pid = r->pid, run_from = t;
                    switches += (unsigned)(inside && !unseen);
                }
                continue;
            }
            if (run_tid < 0 && !UNSEEN(r) && (r->event == TRACE_KERNEL_LOCK || r->event == TRACE_KERNEL_UNLOCK ||
                                r->event == TRACE_IRQ_ENTER || r->event == TRACE_MSG_SEND)) {
                run_from = run_tid == -1 ? w0 : t;                     /* these name who is running */
                run_tid = (long)r->tid, run_pid = r->pid;
            }
            const int x = t >= w0 && t < w1 ? (int)((t - w0) * PW / span) : -1;
            if (r->event == TRACE_IRQ_ENTER && x >= 0) {
                (r->a < 32 ? ticks : irqs)[x]++;                        /* below 32: the timer, a call from another CPU */
                interrupts++;
            } else if (r->event == TRACE_KERNEL_LOCK) {
                lock_at = t;
                if (inside && r->a > worst_wait)
                    worst_wait = r->a;
                if (x >= 0)
                    waited[x] += r->a;
            } else if (r->event == TRACE_KERNEL_UNLOCK && lock_at && x >= 0) {
                held[x] += (uint32_t)(t - lock_at);
                lock_at = 0;
            }
        }
        const uint64_t column = span / PW ? span / PW : 1;
        for (int x = 0; x < PW; x++) {
            uint8_t k[3] = { 16, 16, 16 }, q[3] = { 16, 16, 16 };
            if (irqs[x])
                q[0] = 255, q[1] = 220, q[2] = 0;
            else if (ticks[x])
                q[0] = q[1] = q[2] = 110;
            const uint64_t h = held[x] * 255UL / column, w = waited[x] * 255UL / column;
            if (held[x])
                k[0] = (uint8_t)(h > 175 ? 255 : 80 + h);
            if (w > 12)
                k[0] = 255, k[1] = 0, k[2] = 255;
            for (int y = 0; y < 6; y++) {
                memcpy(pic + 3 * ((size_t)((int)c * ROWH + y) * PW + (size_t)x), q, 3);
                memcpy(pic + 3 * ((size_t)((int)c * ROWH + 34 + y) * PW + (size_t)x), k, 3);
            }
        }
    }
    if (mark >= w0 && mark < w1) {
        const int x = (int)((mark - w0) * PW / span);
        for (int y = 0; y < pic_h; y++)
            memcpy(pic + 3 * ((size_t)y * PW + (size_t)x), white, 3);
    }

    const uint64_t span_us = us_of(span);
    size_t n = (size_t)snprintf(lines[0], 200, "%lu.%03lu ms; busy:", (unsigned long)(span_us / 1000),
                                (unsigned long)(span_us % 1000));
    for (unsigned c = 0; c < cpus; c++)
        n += (size_t)snprintf(lines[0] + n, 200 - n, " cpu%u %lu%%", c, (unsigned long)(busy[c] * 100 / span));
    snprintf(lines[0] + n, 200 - n, "; marks: above interrupts, below the kernel lock (red held, magenta waited for)");
    if (span < st.freq)                                         /* under a second: counts, a rate would mislead */
        snprintf(lines[1], 200, "%lu events, %lu switches, %lu interrupts; longest wait for the kernel lock %lu us",
                 (unsigned long)events, (unsigned long)switches, (unsigned long)interrupts, (unsigned long)us_of(worst_wait));
    else
        snprintf(lines[1], 200, "%lu events, %lu switches, %lu interrupts a second; longest wait for the kernel lock %lu us",
                 (unsigned long)(events * st.freq / span), (unsigned long)(switches * st.freq / span),
                 (unsigned long)(interrupts * st.freq / span), (unsigned long)us_of(worst_wait));
    for (int line = 2; line < LINES; line++) {                  /* the threads that ran most */
        int best = -1;
        for (int i = 0; i < nusage; i++)
            if (usage[i].counts && !is_idle(usage[i].tid) && (best < 0 || usage[i].counts > usage[best].counts))
                best = i;
        lines[line][0] = 0;
        if (best < 0)
            continue;
        uint8_t rgb[3];
        colour_of(usage[best].tid, rgb);
        const unsigned long tenths = (unsigned long)(usage[best].counts * 1000 / span);
        snprintf(lines[line], 200, "  \033[38;2;%u;%u;%um\xe2\x96\x88\xe2\x96\x88\033[0m %-14.14s pid %-3u thread %-3u %3lu.%lu %% of a CPU, ran %u times",
                 rgb[0], rgb[1], rgb[2], thread_name(usage[best].tid), usage[best].pid, usage[best].tid, tenths / 10,
                 tenths % 10, usage[best].switches);
        usage[best].counts = 0;
    }
}

/* ---- a row for each thread ----
 *
 * What "trace run" and "trace view" show: time from left to right, a row
 * for each thread, coloured by what the thread did: ran, waited for a
 * CPU, waited for a server, slept. The names stand in front of the rows. */
#define LABELW  27                      /* columns of text before the picture */
#define TROW    16                      /* a thread's row in the picture: 2 marks, 12 state, 2 free */
#define MAXROWS 30
enum { S_UNKNOWN = -1, S_RUN = -2, S_READY = -3 };     /* or the STATE_ it is blocked in */

static struct row {
    unsigned tid, pid, records;
    int state;
    uint64_t since, ran, ready, served;
    unsigned sends, irqs;
    int seen;
} rows[NTHREADS];
static int nrows;
static unsigned only[16];               /* the processes to show; none: all */
static int nonly;

static int shown_pid(unsigned pid)
{
    for (int i = 0; i < nonly; i++)
        if (only[i] == pid)
            return 1;
    return !nonly;
}

static struct row *row_of(unsigned tid)
{
    for (int i = 0; i < nrows; i++)
        if (rows[i].tid == tid)
            return &rows[i];
    return 0;
}

static void state_colour(int state, uint8_t rgb[3])
{
    static const uint8_t run[3] = { 60, 220, 90 }, ready[3] = { 255, 120, 30 }, server[3] = { 70, 130, 255 },
                         receive[3] = { 62, 62, 70 }, sleep[3] = { 40, 90, 100 }, lock[3] = { 190, 80, 230 },
                         none[3] = { 16, 16, 16 }, other[3] = { 100, 100, 60 };
    const uint8_t *c = state == S_RUN ? run : state == S_READY ? ready : state == S_UNKNOWN ? none :
                       state == 3 || state == 4 ? server : state == 5 ? receive : state == 6 ? sleep :
                       state == 7 || state == 9 || state == 10 || state == 11 ? lock :
                       state == 0 || state == 8 ? none : other;
    memcpy(rgb, c, 3);
}

static void row_fill(int row, int y0, int y1, uint64_t w0, uint64_t w1, uint64_t t0, uint64_t t1, const uint8_t rgb[3])
{
    if (t1 <= w0 || t0 >= w1 || t1 < t0)
        return;
    t0 = t0 < w0 ? w0 : t0;
    t1 = t1 > w1 ? w1 : t1;
    int x0 = (int)((t0 - w0) * PW / (w1 - w0)), x1 = (int)((t1 - w0) * PW / (w1 - w0));
    if (x1 <= x0)
        x1 = x0 + 1;
    for (int y = row * TROW + y0; y < row * TROW + y1; y++)
        for (int x = x0; x < x1 && x < PW; x++)
            memcpy(pic + 3 * ((size_t)y * PW + (size_t)x), rgb, 3);
}

static void row_state(struct row *r, int state, uint64_t t, uint64_t w0, uint64_t w1)
{
    uint8_t rgb[3];
    if (!r || r->state == state)
        return;
    state_colour(r->state, rgb);
    if (r->state != S_UNKNOWN)
        row_fill((int)(r - rows), 2, 14, w0, w1, r->since, t, rgb);
    const uint64_t a = r->since < w0 ? w0 : r->since, b = t > w1 ? w1 : t;
    if (b > a) {
        if (r->state == S_RUN) r->ran += b - a;
        else if (r->state == S_READY) r->ready += b - a;
        else if (r->state == 3 || r->state == 4) r->served += b - a;
    }
    r->state = state;
    r->since = t;
}

/* The first and the last moment the rings tell of. */
static void data_span(uint64_t *first, uint64_t *last)
{
    *first = ~0UL, *last = 0;
    for (unsigned c = 0; c < cpus; c++)
        if (nrec[c]) {
            if (recs[c][0].time < *first) *first = recs[c][0].time;
            if (recs[c][nrec[c] - 1].time > *last) *last = recs[c][nrec[c] - 1].time;
        }
    if (*last <= *first)
        *first = 0, *last = 1;
}

/* The processes to show for a program's name: it, and the servers it sent to. */
static void only_program(const char *name)
{
    nonly = 0;
    for (int i = 0; i < nthreads; i++) {
        const char *base = strrchr(threads[i].name, '/');
        base = base ? base + 1 : threads[i].name;
        if (!strncmp(base, name, strlen(name)) && threads[i].pid && !shown_pid((unsigned)threads[i].pid) && nonly < 8)
            only[nonly++] = (unsigned)threads[i].pid;
        else if (!strncmp(base, name, strlen(name)) && threads[i].pid && !nonly)
            only[nonly++] = (unsigned)threads[i].pid;
    }
    const int own = nonly;
    if (!own)
        return;
    for (unsigned c = 0; c < cpus; c++)
        for (long i = 0; i < nrec[c]; i++) {
            const struct trace_record *r = &recs[c][i];
            int from_it = 0, known = 0;
            if (r->event != TRACE_MSG_SEND || !r->c)
                continue;
            for (int k = 0; k < own; k++)
                from_it |= only[k] == r->pid;
            for (int k = 0; k < nonly; k++)
                known |= only[k] == r->c;
            if (from_it && !known && nonly < 16)
                only[nonly++] = r->c;
        }
}

/* Choose the rows: the threads the records name, the root's first. */
static void choose_rows(unsigned root)
{
    nrows = 0;
    for (unsigned c = 0; c < cpus; c++)
        for (long i = 0; i < nrec[c]; i++) {
            const struct trace_record *r = &recs[c][i];
            if (!r->tid || !shown_pid(r->pid) || is_idle(r->tid) || UNSEEN(r))
                continue;
            struct row *w = row_of(r->tid);
            if (!w && nrows < NTHREADS) {
                w = &rows[nrows++];
                memset(w, 0, sizeof(*w));
                w->tid = r->tid, w->pid = r->pid;
            }
            if (w)
                w->records++;
        }
    while (nrows > MAXROWS) {                   /* too many: without those that did least */
        int least = 0;
        for (int i = 1; i < nrows; i++)
            if (rows[i].records < rows[least].records)
                least = i;
        rows[least] = rows[--nrows];
    }
    for (int i = 1; i < nrows; i++)             /* the root, then by process and thread */
        for (int k = i; k > 0; k--) {
            const struct row *a = &rows[k - 1], *b = &rows[k];
            const unsigned ka = a->pid == root ? 0 : a->pid ? a->pid : 0xffffff;
            const unsigned kb = b->pid == root ? 0 : b->pid ? b->pid : 0xffffff;
            if (ka < kb || (ka == kb && a->tid <= b->tid))
                break;
            const struct row t = rows[k - 1];
            rows[k - 1] = rows[k], rows[k] = t;
        }
}

/* Draw [w0, w1) as thread rows into pic (PW x nrows * TROW). */
static void draw_rows(uint64_t w0, uint64_t w1, uint64_t mark)
{
    static const uint8_t white[3] = { 255, 255, 255 }, yellow[3] = { 255, 220, 0 }, magenta[3] = { 255, 0, 255 };
    long at[MAXCPU];
    memset(pic, 16, (size_t)PW * (size_t)pic_h * 3);
    for (int i = 0; i < nrows; i++) {
        rows[i].state = S_UNKNOWN, rows[i].since = w0, rows[i].seen = 0;
        rows[i].ran = rows[i].ready = rows[i].served = 0, rows[i].sends = rows[i].irqs = 0;
    }
    for (unsigned c = 0; c < cpus; c++)
        at[c] = 0;
    uint64_t last = w0;
    for (;;) {
        int best = -1;
        for (unsigned c = 0; c < cpus; c++)
            if (at[c] < nrec[c] && (best < 0 || recs[c][at[c]].time < recs[best][at[best]].time))
                best = (int)c;
        if (best < 0)
            break;
        const struct trace_record *r = &recs[best][at[best]++];
        const uint64_t t = r->time;
        struct row *w = UNSEEN(r) ? 0 : row_of(r->tid);
        const int inside = t >= w0 && t < w1, first = w && !w->seen;
        last = t;
        if (w)
            w->seen = 1;
        switch (r->event) {
        case TRACE_THREAD_RUNNING: {
            struct row *before = row_of(r->a);
            if (before && before != w && before->state == S_RUN)
                row_state(before, S_READY, t, w0, w1);          /* it lost the CPU without blocking */
            row_state(w, S_RUN, t, w0, w1);
            break;
        }
        case TRACE_THREAD_BLOCKED:
            row_state(w, r->a == 2 ? S_READY : r->a == NSK_TRACE_UNSEEN ? S_UNKNOWN : (int)r->a, t, w0, w1);
            break;
        case TRACE_THREAD_READY:
            if (w && (r->b == 2 || w->state != S_RUN))
                row_state(w, S_READY, t, w0, w1);
            break;
        case TRACE_KERNEL_LOCK: case TRACE_KERNEL_UNLOCK: case TRACE_IRQ_ENTER: case TRACE_MSG_SEND:
            if (w && w->state == S_UNKNOWN) {                   /* these name who is running: */
                w->state = S_RUN;                               /* since before the trace, or (a server) from here */
                w->since = first && !st.follow_flags ? w0 : t;
            }
            if (w && inside && r->event == TRACE_MSG_SEND) {
                row_fill((int)(w - rows), 0, 2, w0, w1, t, t, white);
                w->sends++;
            } else if (w && inside && r->event == TRACE_IRQ_ENTER && r->a >= 32) {
                row_fill((int)(w - rows), 0, 2, w0, w1, t, t, yellow);
                w->irqs++;
            }
            break;
        case TRACE_MUTEX_LOCK:
            if (w && inside)
                row_fill((int)(w - rows), 0, 2, w0, w1, t, t, magenta);
            break;
        case TRACE_MSG_RECEIVE:
            if (w && w->state == S_UNKNOWN && st.follow_flags) {        /* a server takes a message of the program: */
                w->state = S_RUN;                               /* it runs, or a "ready" record follows at once */
                w->since = t;
            }
            break;
        }
    }
    if (st.follow_end && st.follow_end > last)
        last = st.follow_end;
    if (st.state == NSK_TRACE_RUNNING && st.now > last)
        last = st.now;
    for (int i = 0; i < nrows; i++)
        row_state(&rows[i], S_UNKNOWN, last, w0, w1);
    if (mark >= w0 && mark < w1) {
        const int x = (int)((mark - w0) * PW / (w1 - w0));
        for (int y = 0; y < pic_h; y++)
            memcpy(pic + 3 * ((size_t)y * PW + (size_t)x), white, 3);
    }
}

#define TEXTLINES 4
/* The rows with their names, and four lines of text under them. zero:
 * the time the text counts from. */
static void show_rows(uint64_t w0, uint64_t w1, uint64_t zero, uint64_t end, unsigned root, int first, int cols, int text)
{
    char line[320];
    const uint64_t span = w1 - w0;
    if (!text) {
        write_all("\033[?2026h\033[?7l", 13);
        if (!first) {
            const int n = snprintf(line, sizeof(line), "\033[%dA\r", nrows + TEXTLINES);
            write_all(line, (size_t)n);
        }
    }
    for (int i = 0; i < nrows; i++) {
        const struct row *r = &rows[i];
        const unsigned long tenths = (unsigned long)(r->ran * 1000 / span);
        const int n = snprintf(line, sizeof(line), "%s%-12.12s %3u/%-3u %3lu.%lu%%%s\n", text ? "" : "\033[2K",
                               thread_name(r->tid), r->pid, r->tid, tenths / 10, tenths % 10,
                               r->pid == root && root ? " *" : "");
        write_all(line, (size_t)n);
    }
    if (!text && nrows) {
        int n = snprintf(line, sizeof(line), "\033[%dA\033[%dG", nrows, LABELW + 1);
        write_all(line, (size_t)n);
        send_picture(cols - LABELW, nrows);
        n = snprintf(line, sizeof(line), "\033[%dB\r", nrows);
        write_all(line, (size_t)n);
    }
    const uint64_t a = us_of(w0 - zero), b = us_of(w1 - zero), all = us_of(end - zero);
    int n = snprintf(line, sizeof(line), "%s%*s+%lu.%03lu ms%*s+%lu.%03lu ms   (%lu.%03lu ms recorded)\n", text ? "" : "\033[2K",
                     LABELW, "", (unsigned long)(a / 1000), (unsigned long)(a % 1000),
                     cols - LABELW - 26 > 1 ? cols - LABELW - 26 : 1, "", (unsigned long)(b / 1000), (unsigned long)(b % 1000),
                     (unsigned long)(all / 1000), (unsigned long)(all % 1000));
    write_all(line, (size_t)n);
    static const struct { int state; const char *what; } legend[] = {
        { S_RUN, "runs" }, { S_READY, "waits for a CPU" }, { 3, "waits for a server" }, { 5, "waits for a message" },
        { 6, "sleeps" }, { 9, "waits for a lock or a thread" },
    };
    n = snprintf(line, sizeof(line), "%s", text ? "" : "\033[2K");
    for (unsigned i = 0; i < sizeof(legend) / sizeof(legend[0]) && !text; i++) {
        uint8_t rgb[3];
        state_colour(legend[i].state, rgb);
        n += snprintf(line + n, sizeof(line) - (size_t)n, " \033[38;2;%u;%u;%um\xe2\x96\x88\xe2\x96\x88\033[0m %s", rgb[0], rgb[1],
                      rgb[2], legend[i].what);
    }
    n += snprintf(line + n, sizeof(line) - (size_t)n, "%s\n", text ? "" : "; marks: white a message sent, yellow an interrupt");
    write_all(line, (size_t)n);
    uint64_t ran = 0, ready = 0, served = 0;
    unsigned sends = 0, irqs = 0, count = 0;
    for (int i = 0; i < nrows; i++)
        if (!root || rows[i].pid == root) {
            ran += rows[i].ran, ready += rows[i].ready, served += rows[i].served;
            sends += rows[i].sends, irqs += rows[i].irqs, count++;
        }
    n = snprintf(line, sizeof(line), "%s%s%u thread%s: ran %lu.%03lu ms, waited %lu.%03lu ms for a CPU and %lu.%03lu ms for servers; %u messages sent, interrupted %u times\n",
                 text ? "" : "\033[2K", root ? "* the program, " : "", count, count == 1 ? "" : "s",
                 (unsigned long)(us_of(ran) / 1000), (unsigned long)(us_of(ran) % 1000),
                 (unsigned long)(us_of(ready) / 1000), (unsigned long)(us_of(ready) % 1000),
                 (unsigned long)(us_of(served) / 1000), (unsigned long)(us_of(served) % 1000), sends, irqs);
    write_all(line, (size_t)n);
    n = snprintf(line, sizeof(line), "%sto look closer: trace view --from <ms> --ms <ms>; the records: trace list, tools/nsktrace.py\n",
                 text ? "" : "\033[2K");
    write_all(line, (size_t)n);
    if (!text)
        write_all("\033[?7h\033[?2026l", 13);
}

/* Read everything and show [from, from + ms) of it as thread rows (ms 0:
 * to the end). Returns 0 if there was something to show. */
static int view_rows(long from_us, long ms_us, int first, int cols, int text, const char *program)
{
    uint64_t t0, t1;
    if (status() || read_rings(st.entries))
        return -1;
    read_threads();
    data_span(&t0, &t1);
    if (st.follow_end > t1)
        t1 = st.follow_end;
    nonly = 0;
    if (program)
        only_program(program);
    if (program && !nonly) {
        printf("trace: no thread of a program \"%s\" in the records\n", program);
        return -1;
    }
    const unsigned root = program ? only[0] : st.follow_root;
    choose_rows(root);
    if (!nrows) {
        printf("trace: nothing recorded\n");
        return -1;
    }
    uint64_t w0 = t0 + (uint64_t)from_us * st.freq / 1000000;
    uint64_t w1 = ms_us ? w0 + (uint64_t)ms_us * st.freq / 1000000 : t1;
    if (w0 >= t1) {
        printf("trace: only %lu ms were recorded\n", (unsigned long)(us_of(t1 - t0) / 1000));
        return -1;
    }
    if (w1 <= w0)
        w1 = w0 + 1;
    if (pic && pic_h != nrows * TROW) {
        free(pic);
        pic = 0;
    }
    pic_h = nrows * TROW;
    if (!pic)
        pic = malloc((size_t)PW * (size_t)pic_h * 3);
    if (!pic)
        return -1;
    draw_rows(w0, w1, st.trigger_time);
    show_rows(w0, w1, t0, t1, root, first, cols, text);
    return 0;
}

/* Start a program as the shell does: one of the image by its name, or a
 * file (the SD card), read here and handed to the kernel. */
static int launch(const char *path, const char *args, int flags)
{
    struct stat sb;
    static char boot[64], line[224];
    if (!strchr(path, '/') && strlen(path) < sizeof(boot) - 11) {
        snprintf(boot, sizeof(boot), "/proc/boot/%s", path);
        path = boot;
    }
    snprintf(line, sizeof(line), args && *args ? "%s %s" : "%s", path, args);
    if (!strncmp(path, "/proc/boot/", 11) || stat(path, &sb) < 0 || !S_ISREG(sb.st_mode))
        return nsk_run_on(line, 0, 0, flags, 0);
    if (sb.st_size < 64 || sb.st_size > (2 << 20))
        return -ENOEXEC;
    char *image = malloc((size_t)sb.st_size);
    int fd = open(path, O_RDONLY), pid = -ENOMEM;
    long got = 0, n;
    if (image && fd >= 0) {
        while (got < sb.st_size && (n = read(fd, image + got, (size_t)(sb.st_size - got))) > 0)
            got += n;
        struct nsk_run_image r = { image, (size_t)got, line, 0, 0, flags };
        pid = got == sb.st_size ? nsk_run_image(&r) : -EIO;
    }
    if (fd >= 0)
        close(fd);
    free(image);
    return pid;
}

static void show(char lines[LINES][200], int first, int cols, int rows, int text)
{
    char move[64];
    if (!text) {
        write_all("\033[?2026h\033[?7l", 13);
        if (first)
            for (int i = 0; i < rows + LINES; i++)
                write_all("\n", 1);
        int n = snprintf(move, sizeof(move), "\033[%dA\r", rows + LINES);
        write_all(move, (size_t)n);
        send_picture(cols, rows);
        n = snprintf(move, sizeof(move), "\033[%dB\r", rows);
        write_all(move, (size_t)n);
    }
    for (int i = 0; i < LINES; i++) {
        if (!text)
            write_all("\033[2K", 4);
        write_all(lines[i], strlen(lines[i]));
        write_all("\n", 1);
    }
    if (!text)
        write_all("\033[?7h\033[?2026l", 13);
}

static int event_by_name(const char *name)
{
    for (int i = 0; i < TRACE_NEVENTS; i++)
        if (!strcmp(name, event_names[i]))
            return i;
    return -1;
}

int main(void)
{
    static char line[256];
    static char *argv[24];
    static char lines[LINES][200];
    int argc = 0;
    if (nsk_cmdline(line, sizeof(line)) < 0)
        line[0] = 0;
    for (char *word = strtok(line, " \t"); word && argc < 23; word = strtok(0, " \t"))
        argv[argc++] = word;
    const char *cmd = argc > 1 ? argv[1] : "status";
    long ms = 0, frames = 0, cols = 100, after = 2000, wait = 30, text = 0, from = 0, io = 0, alone = 0, tail = 0, by_cpu = 0;
    const char *program = 0;                    /* run: what to start; live, view: whose threads to show */
    int last = argc;                            /* run: the program's own arguments start here */
    for (int i = 2; i < last; i++) {
        if (argv[i][0] != '-' && !program && (!strcmp(cmd, "run") || !strcmp(cmd, "live") || !strcmp(cmd, "view"))) {
            program = argv[i];
            if (!strcmp(cmd, "run"))
                last = i + 1;
            continue;
        }
        if (!strcmp(argv[i], "--from") && i + 1 < argc) from = atol(argv[++i]);
        else if (!strcmp(argv[i], "--io")) io = 1;
        else if (!strcmp(argv[i], "--alone")) alone = 1;
        else if (!strcmp(argv[i], "--tail")) tail = 1;
        else if (!strcmp(argv[i], "--cpus")) by_cpu = 1;
        else
        if (!strcmp(argv[i], "--ms") && i + 1 < argc) ms = atol(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atol(argv[++i]);
        else if (!strcmp(argv[i], "--cols") && i + 1 < argc) cols = atol(argv[++i]);
        else if (!strcmp(argv[i], "--after") && i + 1 < argc) after = atol(argv[++i]);
        else if (!strcmp(argv[i], "--wait") && i + 1 < argc) wait = atol(argv[++i]);
        else if (!strcmp(argv[i], "--text")) text = 1;
    }
    const long ms_given = ms;                   /* view and run: 0 is all there is */
    ms = ms < 1 ? 200 : ms > 10000 ? 10000 : ms;
    cols = cols < 20 || cols > 300 ? 100 : cols;
    if (status())
        return 1;
    unsigned shown = 0;                         /* CPUs that have a ring in use */
    for (unsigned c = 0; c < cpus; c++)
        if (st.logged[c] || c == 0)
            shown = c + 1;

    if (!strcmp(cmd, "start")) {
        uint64_t mask = 0;
        for (int i = 2; i < argc; i++)
            if (event_by_name(argv[i]) >= 0)
                mask |= 1UL << event_by_name(argv[i]);
            else {
                printf("trace: no event \"%s\" (see \"use trace\")\n", argv[i]);
                return 1;
            }
        nsk_trace(NSK_TRACE_START, (long)mask, 0, 0);
        printf("trace: recording, %u records for each CPU\n", st.entries);
    } else if (!strcmp(cmd, "stop")) {
        nsk_trace(NSK_TRACE_STOP, 0, 0, 0);
    } else if (!strcmp(cmd, "status")) {
        static const char *const states[] = { "off", "recording", "trigger seen, counting down", "stopped: a snapshot" };
        if (st.follow_flags)
            printf("trace: following pid %u and what it uses (trace run)%s\n", st.follow_root,
                   st.follow_end ? "; it has ended" : st.state == NSK_TRACE_FROZEN ? "; a ring was full" : "");
        printf("trace: %s; %u CPUs, %u records each (%u KiB), timer %lu Hz\n", states[st.state & 3], st.cpus, st.entries,
               st.entries * (unsigned)sizeof(struct trace_record) / 1024, (unsigned long)st.freq);
        for (unsigned c = 0; c < cpus; c++)
            printf("  cpu%u: %lu records written\n", c, (unsigned long)st.logged[c]);
        if (st.trigger_event)
            printf("  trigger: %s%s, then %u records; %s\n", event_names[(st.trigger_event - 1) % TRACE_NEVENTS],
                   st.trigger_value == 0xffffffffu ? "" : " with a value", st.trigger_after,
                   st.trigger_time ? "seen" : "not seen yet");
    } else if (!strcmp(cmd, "trigger")) {
        const int event = argc > 2 ? event_by_name(argv[2]) : -1;
        long value = 0xffffffffL, least = 0;
        if (event < 0) {
            printf("trace: trigger on which event? (see \"use trace\")\n");
            return 1;
        }
        if (argc > 3 && argv[3][0] != '-') {
            const char *v = argv[3];
            if (!strncmp(v, ">=", 2))
                least = NSK_TRACE_AT_LEAST, v += 2;
            value = (long)strtoul(v, 0, 0);
        }
        if (st.state != NSK_TRACE_RUNNING)
            nsk_trace(NSK_TRACE_START, 0, 0, 0);
        if (nsk_trace(NSK_TRACE_TRIGGER, event | least, value, after) < 0) {
            printf("trace: the kernel refused the trigger\n");
            return 1;
        }
        printf("trace: recording; stops %ld records after \"%s\"%s. \"trace snap\" waits for it and shows it.\n", after,
               event_names[event], value == 0xffffffffL ? "" : " with that value");
    } else if (!strcmp(cmd, "list")) {
        if (read_rings(st.entries))
            return 1;
        read_threads();
        list(argc > 2 && argv[2][0] != '-' ? atol(argv[2]) : 40, 0);
    } else if (!strcmp(cmd, "dump") && argc > 2) {
        int fd = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || dump_to(fd, 0)) {
            printf("trace: cannot write %s\n", argv[2]);
            return 1;
        }
        close(fd);
        printf("trace: records written to %s\n", argv[2]);
    } else if (!strcmp(cmd, "serve")) {
        return serve(argc > 2 ? atoi(argv[2]) : 5152);
    } else if (!strcmp(cmd, "run")) {
        static char args[224];
        size_t n = 0;
        if (!program) {
            printf("trace: run which program? (trace run net_run --container /sd/detect.tflite)\n");
            return 1;
        }
        args[0] = 0;
        for (int i = last; i < argc; i++) {
            n += (size_t)snprintf(args + n, sizeof(args) - n, "%s%s", i > last ? " " : "", argv[i]);
            if (n >= sizeof(args) - 1)
                break;
            if (!strcmp(argv[i], "--use_npu"))
                io = 1;                         /* as the shell does: these drive hardware themselves */
        }
        if (!strcmp(program, "detect"))
            io = 1;
        /* The kernel records the next process we start, the ones that one
         * starts and the servers it sends to; nothing else. */
        nsk_trace(NSK_TRACE_START, 0, NSK_FOLLOW_ON | (alone ? 0 : NSK_FOLLOW_SERVERS) | (tail ? 0 : NSK_FOLLOW_HEAD), 0);
        const int pid = launch(program, args, io ? NSK_RUN_IO : 0);
        if (pid <= 0) {
            nsk_trace(NSK_TRACE_STOP, 0, 0, 0);
            printf("trace: cannot start %s (%d)%s\n", program, pid, pid == -EPERM ? ": no I/O privilege to pass on" : "");
            return 1;
        }
        long waited = 0;
        for (status(); st.state == NSK_TRACE_RUNNING && waited < wait * 1000; waited += 20) {
            usleep(20000);
            status();
        }
        const int full = st.state == NSK_TRACE_FROZEN && !st.follow_end;
        if (st.state == NSK_TRACE_RUNNING)
            nsk_trace(NSK_TRACE_STOP, 0, 0, 0);
        usleep(100000);                         /* let the program's last words out first */
        if (view_rows(0, 0, 1, (int)cols, (int)text, 0))
            return 1;
        if (full)
            printf("trace: %s (pid %d) still runs; a ring was full, so this is its beginning (--tail keeps the end, --alone leaves the servers out)\n",
                   program, pid);
        else if (!st.follow_end)
            printf("trace: %s (pid %d) still runs after %ld s (--wait); this is what was recorded\n", program, pid, wait);
    } else if (!strcmp(cmd, "view") && !by_cpu) {
        return view_rows(from * 1000, ms_given * 1000, 1, (int)cols, (int)text, program) ? 1 : 0;
    } else if (!strcmp(cmd, "live") && program) {
        if (st.state != NSK_TRACE_RUNNING) {
            nsk_trace(NSK_TRACE_START, 0, 0, 0);
            usleep((unsigned long)ms * 1000);
        }
        for (long done = 0; !frames || done < frames; done++) {
            uint64_t t0, t1;
            if (status() || read_rings(16384))
                return 1;
            data_span(&t0, &t1);
            const long have = (long)us_of(t1 - t0), want = ms * 1000;
            read_threads();
            nonly = 0;
            only_program(program);
            if (!nonly) {
                printf("trace: no thread of a program \"%s\" runs\n", program);
                return 1;
            }
            choose_rows(only[0]);
            if (!pic)
                pic = malloc((size_t)PW * (size_t)MAXROWS * TROW * 3);
            if (!pic)
                return 1;
            if (!nrows) {                               /* it did nothing in this window: look again */
                static int quiet;
                if (++quiet > 12) {
                    printf("trace: %s has done nothing for 5 s\n", program);
                    return 1;
                }
                usleep(400000);
                done--;
                continue;
            }
            static int rows_before;
            if (done && nrows != rows_before) {         /* a thread came or went: start below */
                done = 0;
            }
            rows_before = nrows;
            pic_h = nrows * TROW;
            const uint64_t w0 = have > want ? t1 - (uint64_t)want * st.freq / 1000000 : t0;
            draw_rows(w0, t1, 0);
            show_rows(w0, t1, w0, t1, only[0], !done, (int)cols, (int)text);
            usleep(400000);
        }
    } else if (!strcmp(cmd, "live") || !strcmp(cmd, "snap") || !strcmp(cmd, "view")) {
        const int snap = !strcmp(cmd, "snap"), view = !strcmp(cmd, "view");
        if (snap) {
            for (long waited = 0; st.state != NSK_TRACE_FROZEN; waited += 50) {
                if (!st.trigger_event || waited >= wait * 1000) {
                    printf(st.trigger_event ? "trace: the trigger has not come in %ld s\n"
                                            : "trace: no trigger is set (trace trigger <event>)\n", wait);
                    return 1;
                }
                usleep(50000);
                status();
            }
        } else if (st.state != NSK_TRACE_RUNNING && !view) {
            nsk_trace(NSK_TRACE_START, 0, 0, 0);
            usleep((unsigned long)ms * 1000);
            status();
        }
        for (unsigned c = 0; c < cpus; c++)
            if (st.logged[c])
                shown = c + 1;
        pic_h = (int)shown * ROWH;
        pic = malloc((size_t)PW * (size_t)pic_h * 3);
        if (!pic)
            return 1;
        const uint64_t window = (uint64_t)ms * st.freq / 1000;
        const int rows = (int)(cols * pic_h / PW / 2) + 1;      /* cells are twice as high as wide */
        const unsigned saved = cpus;
        cpus = shown;
        for (long done = 0; snap || view ? done < 1 : (!frames || done < frames); done++) {
            status();
            cpus = shown;
            if (read_rings(snap || view ? (long)st.entries : 8192))
                return 1;
            read_threads();
            if (snap) {
                const uint64_t w0 = st.trigger_time > window / 2 ? st.trigger_time - window / 2 : 0;
                draw(w0, w0 + window, st.trigger_time, lines);
                snprintf(lines[1], 200, "snapshot: the trigger \"%s\" came on cpu%u (the white line); \"trace list\" and nsktrace.py have the records",
                         event_names[(st.trigger_event - 1) % TRACE_NEVENTS], st.trigger_cpu);
            } else if (view) {
                uint64_t t0, t1;
                data_span(&t0, &t1);
                const uint64_t w0 = t0 + (uint64_t)from * st.freq / 1000;
                draw(w0, ms_given ? w0 + window : t1 > w0 ? t1 : w0 + 1, st.trigger_time, lines);
            } else {
                draw(st.now > window ? st.now - window : 0, st.now, 0, lines);
            }
            show(lines, !done, (int)cols, rows, (int)text);
            if (!snap && !view)
                usleep(400000);
        }
        cpus = saved;
        if (snap) {
            printf("around the trigger:\n");
            list(16, st.trigger_time);
        }
    } else {
        printf("trace: run <program>, view, start, stop, status, live, trigger, snap, list, dump <file> or serve (see \"use trace\")\n");
        return 1;
    }
    return 0;
}
