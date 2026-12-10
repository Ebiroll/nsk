/*
 * Unit tests, run by init at boot as kernel threads. Each test checks one
 * kernel service through the public kernel-call API (neutrino.h, sync.h);
 * the few that look inside the kernel (allocators, IFS, formatting) mask
 * interrupts around direct calls, since kernel code is not reentrant.
 *
 * To add a test: write a static function that ends in CHECK(...), and call
 * it from unit_tests() at the bottom.
 */
#include "kernel.h"
#include "iomsg.h"
#include "nskinfo.h"

void result(const char *name, int ok, const char *detail);     /* apps/init.c */

static char detail[72];
#define CHECK(name, cond, ...) do { \
    ksnprintf(detail, sizeof(detail), __VA_ARGS__); result(name, (cond), detail); } while (0)

static void spin_ms(unsigned ms)
{
    uint64_t end = ClockTime() + (uint64_t)ms * 1000000ULL;
    while (ClockTime() < end)
        ;
}

static void wait_for(volatile int *count, int n)
{
    for (int i = 0; i < 500 && *count < n; i++)
        delay(2);
}

/* ---- formatting and string routines --------------------------------------- */

static void t_format(void)
{
    char b[64];
    int ok = 1, n = 0;
#define FMT(want, ...) do { ksnprintf(b, sizeof(b), __VA_ARGS__); n++; \
        if (strcmp(b, want)) { ok = 0; kprintf("    got [%s], want [%s]\n", b, want); } } while (0)
    FMT("   42|42   |00042", "%5d|%-5d|%05d", 42, 42, 42);
    FMT("-2147483648", "%d", -2147483647 - 1);
    FMT("ff FF 10 3000000000", "%x %X %o %u", 255, 255, 8, 3000000000u);
    FMT("-5 123456789abc 7", "%ld %lx %zu", -5L, 0x123456789abcUL, (size_t)7);
    FMT("ab|      ab|ab      |", "%s|%8s|%-8s|", "ab", "ab", "ab");
    FMT("x% (null)", "%c%% %s", 'x', (char *)0);
    FMT("0x1000", "%p", (void *)0x1000);
#undef FMT
    int len = ksnprintf(b, 4, "abcdef");
    ok = ok && len == 6 && !strcmp(b, "abc");
    CHECK("kernel printf formats", ok, "%d format strings and truncation", n);
}

static void t_string(void)
{
    char a[16], z[16];
    memset(a, 'x', sizeof(a));
    memcpy(a, "hello", 6);
    memset(z, 0, sizeof(z));
    const char *end;
    int ok = strlen(a) == 5 && a[6] == 'x' && !strcmp(a, "hello") && strcmp("abc", "abd") < 0 &&
             strcmp("b", "a") > 0 && !strncmp("abcX", "abcY", 3) && strncmp("abcX", "abcY", 4) &&
             !memcmp(z, z + 8, 8) && memcmp(a, z, 4) &&
             strtol_simple("  -123x", &end) == -123 && *end == 'x';
    CHECK("string and memory routines", ok, "strlen strcmp strncmp memcmp memcpy memset strtol");
}

/* ---- allocators and the image filesystem (kernel internals) ---------------- */

static void t_alloc(void)
{
    uint64_t d = irq_save();
    kernel_lock();
    size_t heap0 = kheap_free(), pages0 = page_free_count();
    uint8_t *a = kmalloc(100), *b = kmalloc(5000), *c = kmalloc(1);
    int ok = a && b && c && !((uintptr_t)a & 15) && !((uintptr_t)b & 15) && !((uintptr_t)c & 15) &&
             (a + 100 <= b || b + 5000 <= a) && c != a && c != b;
    kfree(b);
    uint8_t *b2 = kmalloc(4000);
    ok = ok && b2 == b;                         /* first fit reuses the hole */
    kfree(a); kfree(b2); kfree(c);
    ok = ok && kheap_free() == heap0;           /* everything coalesced again */

    uint64_t *p = page_alloc(), *q = page_alloc();
    ok = ok && p && q && p != q && !((uintptr_t)p & (PAGE_SIZE - 1)) && p[0] == 0 && p[511] == 0;
    p[0] = p[511] = ~0UL;
    page_free(p);
    uint64_t *r = page_alloc();
    ok = ok && r == p && r[0] == 0 && r[511] == 0;      /* reused, and zeroed again */
    page_free(r); page_free(q);
    ok = ok && page_free_count() == pages0;
    kernel_unlock();
    irq_restore(d);
    CHECK("kmalloc and page allocator", ok, "align, reuse, coalesce, zeroing, no leak");
}

static void t_ifs(void)
{
    struct ifs_entry e, m, l;
    uint32_t pos = 0;
    int n = 0, dirs = 0;
    char longpath[200];
    memset(longpath, 'a', sizeof(longpath) - 1);
    longpath[sizeof(longpath) - 1] = 0;

    uint64_t d = irq_save();
    while (ifs_next(&pos, &e)) {
        n++;
        dirs += S_ISDIR(e.mode);
    }
    int ok = n >= 9 && dirs >= 3 &&
             !ifs_lookup("etc/", &e) && S_ISDIR(e.mode) &&
             !ifs_lookup("/etc/motd", &m) && !ifs_lookup("etc/issue", &l) && l.data == m.data &&
             ifs_lookup(longpath, &e) == -EINVAL && ifs_lookup("/etc/mot", &e) == -ESRCH &&
             !ifs_lookup("/proc/boot/hello", &e) && e.size > 1000 && !memcmp(e.data, "\177ELF", 4);
    irq_restore(d);
    CHECK("IFS directory and lookups", ok, "%d entries, %d directories", n, dirs);
}

/* ---- error returns ---------------------------------------------------------- */

static void t_errors(void)
{
    struct sigevent ev;
    char buf[8];
    SIGEV_PULSE_INIT(&ev, 1, 10, 1, 0);
    struct { const char *what; long got, want; } c[] = {
        { "MsgSend bad coid",       MsgSend(999, "x", 1, 0, 0),             -ESRCH },
        { "MsgSend coid 0",         MsgSend(0, "x", 1, 0, 0),               -ESRCH },
        { "MsgReceive bad chid",    MsgReceive(999, buf, sizeof(buf), 0),   -ESRCH },
        { "MsgReply bad rcvid",     MsgReply(999, 0, 0, 0),                 -ESRCH },
        { "ConnectAttach bad chid", ConnectAttach(0, 0, 999, 0, 0),         -ESRCH },
        { "MsgSendPulse bad coid",  MsgSendPulse(999, 10, 1, 1),            -ESRCH },
        { "ThreadJoin self",        ThreadJoin(gettid(), 0),                -EDEADLK },
        { "ThreadJoin bad tid",     ThreadJoin(999, 0),                     -ESRCH },
        { "SchedSet prio 0",        SchedSet(0, 0, SCHED_RR, 0),            -EINVAL },
        { "SchedSet prio 300",      SchedSet(0, 0, SCHED_RR, 300),          -EINVAL },
        { "SchedGet bad tid",       SchedGet(0, 999, 0),                    -ESRCH },
        { "ThreadCreate prio 300",  nsk_spawn(0, 0, 300, SCHED_RR, "x", 0, 0, 0), -EINVAL },
        { "InterruptAttach irq 5",  InterruptAttachEvent(5, &ev, 0),        -EINVAL },
        { "unknown kernel call",    __kercall(999, 0, 0, 0, 0, 0),          -ENOSYS },
    };
    int n = (int)(sizeof(c) / sizeof(c[0])), bad = 0;
    for (int i = 0; i < n; i++)
        if (c[i].got != c[i].want) {
            bad++;
            kprintf("    %s: got %ld, want %ld\n", c[i].what, c[i].got, c[i].want);
        }
    CHECK("error returns", !bad, "%d bad-argument calls refused correctly", n - bad);
}

/* ---- messages: MsgError, truncation, queue order, pulses ------------------- */

static int msg_chid;
static volatile int srv_canary_ok;

static void *msg_server(void *arg)
{
    (void)arg;
    struct { char in[8]; char canary[4]; } b;
    for (;;) {
        memcpy(b.canary, "CANA", 4);
        int rcvid = MsgReceive(msg_chid, b.in, sizeof(b.in), 0);
        srv_canary_ok = !memcmp(b.canary, "CANA", 4);
        if (rcvid <= 0)
            continue;
        if (b.in[0] == 'E')
            MsgError(rcvid, EPERM);
        else if (b.in[0] == 'Q')
            { MsgReply(rcvid, 0, 0, 0); return 0; }
        else
            MsgReply(rcvid, 16, "0123456789abcdef", 16);
    }
}

static void t_msg_edges(void)
{
    msg_chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, msg_chid, 0, 0);
    nsk_spawn(msg_server, 0, 15, SCHED_RR, "msg-server", 0, 0, 0);

    long e = MsgSend(coid, "E", 2, 0, 0);
    struct { char r[4]; char canary[4]; } rb;
    memcpy(rb.canary, "CANA", 4);
    long t = MsgSend(coid, "This message is longer than the server's buffer", 48, rb.r, sizeof(rb.r));
    int ok = e == -EPERM && t == 16 && !memcmp(rb.r, "0123", 4) && !memcmp(rb.canary, "CANA", 4) &&
             srv_canary_ok;
    MsgSend(coid, "Q", 2, 0, 0);
    CHECK("MsgError and truncation", ok, "error %ld, long message and long reply cut to fit", e);
}

static int ord_chid, ord_coid;

static void *ord_client(void *arg)
{
    char id = (char)(long)arg;
    MsgSend(ord_coid, &id, 1, 0, 0);
    return 0;
}

static void t_send_order(void)
{
    ord_chid = ChannelCreate(0);
    ord_coid = ConnectAttach(0, 0, ord_chid, 0, 0);
    /* all three run at once (they outrank us) and block in MsgSend */
    nsk_spawn(ord_client, (void *)12, 12, SCHED_RR, "client-12", 0, 0, 0);
    nsk_spawn(ord_client, (void *)14, 14, SCHED_RR, "client-14", 0, 0, 0);
    nsk_spawn(ord_client, (void *)13, 13, SCHED_RR, "client-13", 0, 0, 0);
    int order[3], prio_seen[3];
    for (int i = 0; i < 3; i++) {
        char id = 0;
        struct sched_param sp;
        int rcvid = MsgReceive(ord_chid, &id, 1, 0);
        SchedGet(0, 0, &sp);
        order[i] = id;
        prio_seen[i] = sp.sched_curpriority;    /* we float to the sender's priority */
        MsgReply(rcvid, 0, 0, 0);
    }
    struct sched_param sp;
    SchedGet(0, 0, &sp);
    int ok = order[0] == 14 && order[1] == 13 && order[2] == 12 &&
             prio_seen[0] == 14 && prio_seen[1] == 13 && prio_seen[2] == 12 &&
             sp.sched_curpriority == sp.sched_priority;
    CHECK("send queue priority order", ok, "received from prio %d, %d, %d; ran at each",
          order[0], order[1], order[2]);
}

static void *info_client(void *arg)
{
    char reply[4];
    MsgSend((int)(long)arg, "12345", 5, reply, sizeof(reply));
    return 0;
}

static void t_msg_info(void)
{
    int chid = ChannelCreate(0), coid = ConnectAttach(0, 0, chid, 0, 0);
    struct _msg_info mi;
    char buf[3];
    memset(&mi, 0xff, sizeof(mi));
    int tid = nsk_spawn(info_client, (void *)(long)coid, 13, SCHED_RR, "info-client", 0, 0, 0);
    int rcvid = MsgReceive(chid, buf, sizeof(buf), &mi);
    MsgReply(rcvid, 0, 0, 0);
    ChannelDestroy(chid);
    CHECK("MsgReceive sender info", (rcvid & 0xff) == tid && mi.pid == 0 && mi.tid == tid &&
          mi.chid == chid && mi.coid == coid && mi.scoid == coid && mi.msglen == 3 &&
          mi.srcmsglen == 5 && mi.dstmsglen == 4 && mi.priority == 13,
          "tid %d, coid %d, sent %d, got %d, prio %d", mi.tid, mi.coid, mi.srcmsglen,
          mi.msglen, mi.priority);
}

static void t_files(void)                   /* the IFS server and the path manager */
{
    struct { struct _io_connect c; char path[32]; } open_msg = { { _IO_CONNECT, 0, 0, 10, 0 },
                                                                 "/etc/motd" };
    struct _io_read rd = { _IO_READ, sizeof(rd), 7, 0, 0 };
    struct _io_close cl = { _IO_CLOSE, sizeof(cl), 0 };
    char buf[16] = "";
    int fd = nsk_path_open("/etc/motd");                 /* no such name: falls to "/" */
    long o = MsgSend(fd, &open_msg, sizeof(open_msg), 0, 0);
    long n = MsgSend(fd, &rd, sizeof(rd), buf, sizeof(buf));
    long n2 = MsgSend(fd, &rd, sizeof(rd), buf + 7, sizeof(buf) - 7);   /* continues */
    MsgSend(fd, &cl, sizeof(cl), 0, 0);
    long after = MsgSend(fd, &rd, sizeof(rd), buf, sizeof(buf));        /* closed */
    memcpy(open_msg.path, "/no/such", 9);
    long missing = MsgSend(fd, &open_msg, sizeof(open_msg), 0, 0);
    ConnectDetach(fd);
    int dev = nsk_path_open("/dev/ser1");                /* longest name wins over "/" */
    struct nsk_name_info nm = { 0 };
    int serial_chid = 0;
    for (int i = 0; i < MAX_NAMES; i++)
        if (!nsk_info(NSK_INFO_NAME, i, &nm) && !strcmp(nm.path, "/dev/ser1"))
            serial_chid = nm.chid;
    ConnectDetach(dev);
    CHECK("files by message (IFS server)", fd > 0 && o == 0 && n == 7 && n2 == 7 &&
          !memcmp(buf, "Welcome to NSK", 14) && after == -EBADF && missing == -ENOENT &&
          dev > 0 && serial_chid > 0, "open, two reads \"%s\", close, ENOENT", buf);
}

static void t_info(void)
{
    struct nsk_thread_info ti;
    struct nsk_sys_info si;
    int found = 0, r0 = nsk_info(NSK_INFO_SYS, 0, &si);
    for (int i = 0; r0 == 0 && i < si.max_threads; i++)
        if (!nsk_info(NSK_INFO_THREAD, i, &ti) && ti.tid == gettid())
            found = ti.state == STATE_RUNNING && ti.prio == 10 && !strcmp(ti.name, "init") &&
                    ti.pid == 0 && ti.stack_kb == 16;
    CHECK("thread and system info", found && si.pages_free > 1000 && si.max_threads == MAX_THREADS &&
          nsk_info(NSK_INFO_THREAD, 999, &ti) == -EINVAL && nsk_info(9, 0, &ti) == -EINVAL,
          "found ourselves; %lu pages free", si.pages_free);
}

static void t_pulse_queue(void)
{
    int chid = ChannelCreate(0), coid = ConnectAttach(0, 0, chid, 0, 0);
    int sent = 0, in_order = 1;
    for (int i = 0; i < PULSE_QLEN; i++)
        sent += MsgSendPulse(coid, 10, i, 1000 + i) == 0;
    int overflow = MsgSendPulse(coid, 10, 99, 0);
    for (int i = 0; i < PULSE_QLEN; i++) {
        struct _pulse p;
        int r = MsgReceive(chid, &p, sizeof(p), 0);
        in_order &= r == 0 && p.code == i && p.value.sival_int == 1000 + i;
    }
    CHECK("pulse queue", sent == PULSE_QLEN && overflow == -EAGAIN && in_order,
          "%d queued in order, one more refused (%d)", sent, overflow);
}

/* ---- scheduling ----------------------------------------------------------------- */

static char sched_log[32];
static volatile int sched_n, sched_done;

static void log_put(char c)
{
    uint64_t d = irq_save();
    if (sched_n < (int)sizeof(sched_log) - 1)
        sched_log[sched_n++] = c;
    irq_restore(d);
}

static void *slice_worker(void *arg)        /* three 6 ms bursts: longer than a timeslice */
{
    for (int i = 0; i < 3; i++) {
        log_put((char)(long)arg);
        spin_ms(6);
    }
    sched_done++;
    return 0;
}

static void *yield_worker(void *arg)
{
    for (int i = 0; i < 4; i++) {
        log_put((char)(long)arg);
        SchedYield();
    }
    sched_done++;
    return 0;
}

static void run_pair(void *(*fn)(void *), int policy)
{
    memset(sched_log, 0, sizeof(sched_log));
    sched_n = sched_done = 0;
    nsk_spawn(fn, (void *)'A', 9, policy, "sched-a", 0, 0, 0);     /* below init: start together */
    nsk_spawn(fn, (void *)'B', 9, policy, "sched-b", 0, 0, 0);
    wait_for(&sched_done, 2);
}

static void t_policies(void)
{
    char fifo[16], rr[16];
    run_pair(slice_worker, SCHED_FIFO);
    memcpy(fifo, sched_log, sizeof(fifo));
    run_pair(slice_worker, SCHED_RR);
    memcpy(rr, sched_log, sizeof(rr));
    /* FIFO: A is never timesliced. RR: B gets in before A has finished. */
    CHECK("SCHED_FIFO vs SCHED_RR", !strcmp(fifo, "AAABBB") && strcmp(rr, "AAABBB") && strlen(rr) == 6,
          "FIFO ran %s, RR ran %s", fifo, rr);

    run_pair(yield_worker, SCHED_FIFO);
    CHECK("SchedYield", !strcmp(sched_log, "ABABABAB"), "two FIFO threads alternated: %s", sched_log);
}

static volatile int boosted_ran;

static void *low_thread(void *arg)
{
    (void)arg;
    boosted_ran = 1;
    return 0;
}

static void t_schedset(void)
{
    struct sched_param sp;
    int policy = SchedGet(0, 0, &sp);
    boosted_ran = 0;
    int tid = nsk_spawn(low_thread, 0, 5, SCHED_FIFO, "low", 0, 0, 0);
    spin_ms(3);
    int before = boosted_ran;                   /* prio 5 cannot run while we spin at 10 */
    SchedSet(0, tid, 0, 20);                    /* now it outranks us: runs at once */
    int after = boosted_ran;
    CHECK("SchedSet and SchedGet", policy == SCHED_RR && sp.sched_priority == 10 && !before && after,
          "raising a thread above us preempted us immediately");
}

static void t_time(void)
{
    uint64_t prev = ClockTime(), total = 0;
    int monotonic = 1;
    for (int i = 0; i < 2000; i++) {
        uint64_t now = ClockTime();
        monotonic &= now >= prev;
        prev = now;
    }
    delay(1);                                   /* line up with a tick */
    for (int i = 0; i < 5; i++) {
        uint64_t t0 = ClockTime();
        delay(10);
        total += ClockTime() - t0;
    }
    uint64_t avg_us = total / 5000;
    CHECK("clock and sleep", monotonic && avg_us >= 9000 && avg_us <= 20000,
          "ClockTime monotonic; delay(10) took %lu us on average", avg_us);
}

static void *join_target(void *arg)
{
    delay(5);
    return (void *)((long)arg + 1);
}

static void t_join(void)
{
    void *value = 0;
    int tid = nsk_spawn(join_target, (void *)1233, 9, SCHED_RR, "joinee", 0, 0, 0);
    int r = ThreadJoin(tid, &value);
    CHECK("ThreadJoin (kernel threads)", r == 0 && (long)value == 1234, "returned %ld", (long)value);
}

/* ---- mutex ------------------------------------------------------------------------ */

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile int counter, workers_done;

static void *mutex_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < 150; i++) {
        pthread_mutex_lock(&mtx);
        int v = counter;
        if (i % 10 == 0)
            SchedYield();                       /* give the others every chance to barge in */
        counter = v + 1;
        pthread_mutex_unlock(&mtx);
    }
    workers_done++;
    return 0;
}

static void t_mutex(void)
{
    counter = workers_done = 0;
    for (int i = 0; i < 4; i++)
        nsk_spawn(mutex_worker, 0, 9, SCHED_RR, "mutex-worker", 0, 0, 0);
    wait_for(&workers_done, 4);
    CHECK("mutex: mutual exclusion", counter == 600 && mtx.__owner == 0,
          "4 threads, counter %d of 600", counter);

    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    int not_owner = pthread_mutex_unlock(&m);
    int first = pthread_mutex_lock(&m);
    int again = pthread_mutex_lock(&m);
    int busy = pthread_mutex_trylock(&m);
    int unlock = pthread_mutex_unlock(&m);
    CHECK("mutex: errors", not_owner == EPERM && !first && again == EDEADLK && busy == 16 &&
          !unlock && m.__owner == 0, "unlock by non-owner %d, relock %d, trylock %d",
          not_owner, again, busy);
}

/* Priority inversion: low holds the mutex, high wants it, a medium thread
 * hogs the CPU. Without inheritance the hog would starve low for ever. */
static pthread_mutex_t pi_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile int pi_low_max, pi_low_after, pi_hog_stop, pi_high_done;
static volatile uint64_t pi_wait_ns;

static void *pi_low(void *arg)
{
    (void)arg;
    struct sched_param sp;
    pthread_mutex_lock(&pi_mtx);
    uint64_t end = ClockTime() + 15000000ULL;
    while (ClockTime() < end) {                 /* 15 ms of "work" under the lock */
        SchedGet(0, 0, &sp);
        if (sp.sched_curpriority > pi_low_max)
            pi_low_max = sp.sched_curpriority;
    }
    pthread_mutex_unlock(&pi_mtx);
    SchedGet(0, 0, &sp);
    pi_low_after = sp.sched_curpriority;
    return 0;
}

static void *pi_hog(void *arg)
{
    (void)arg;
    while (!pi_hog_stop)
        ;
    return 0;
}

static void *pi_high(void *arg)
{
    (void)arg;
    uint64_t t0 = ClockTime();
    pthread_mutex_lock(&pi_mtx);
    pi_wait_ns = ClockTime() - t0;
    pthread_mutex_unlock(&pi_mtx);
    pi_high_done = 1;
    return 0;
}

static void t_inheritance(void)
{
    nsk_spawn(pi_low, 0, 5, SCHED_FIFO, "pi-low", 0, 0, 0);
    delay(2);                                               /* low takes the mutex */
    nsk_spawn(pi_hog, 0, 8, SCHED_FIFO, "pi-hog", 0, 0, 0);
    nsk_spawn(pi_high, 0, 30, SCHED_FIFO, "pi-high", 0, 0, 0);     /* blocks on the mutex */
    delay(60);
    pi_hog_stop = 1;
    delay(5);
    CHECK("mutex: priority inheritance", pi_high_done && pi_low_max == 30 && pi_low_after == 5 &&
          pi_wait_ns < 40000000ULL, "low ran at %d, high waited %lu us, low back at %d",
          pi_low_max, pi_wait_ns / 1000, pi_low_after);
}

/* ---- condition variable: two consumers, one producer ---------------------------- */

static pthread_mutex_t q_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_cond = PTHREAD_COND_INITIALIZER;
static int q_items[8], q_count, q_closed;
static volatile int q_sum, q_taken[2], q_exited;

static void *consumer(void *arg)
{
    long id = (long)arg;
    pthread_mutex_lock(&q_mtx);
    for (;;) {
        while (!q_count && !q_closed)
            pthread_cond_wait(&q_cond, &q_mtx);
        if (!q_count)
            break;
        q_sum += q_items[--q_count];
        q_taken[id]++;
    }
    pthread_mutex_unlock(&q_mtx);
    q_exited++;
    return 0;
}

static void t_condvar(void)
{
    nsk_spawn(consumer, (void *)0, 12, SCHED_RR, "consumer-0", 0, 0, 0);
    nsk_spawn(consumer, (void *)1, 12, SCHED_RR, "consumer-1", 0, 0, 0);
    for (int v = 1; v <= 20; v++) {
        pthread_mutex_lock(&q_mtx);
        q_items[q_count++] = v;
        if (v % 4 == 0) {                       /* sometimes two at once, for both consumers */
            q_items[q_count++] = 100;
            pthread_cond_broadcast(&q_cond);
        } else {
            pthread_cond_signal(&q_cond);
        }
        pthread_mutex_unlock(&q_mtx);
    }
    pthread_mutex_lock(&q_mtx);
    q_closed = 1;
    pthread_cond_broadcast(&q_cond);            /* both must wake up and leave */
    pthread_mutex_unlock(&q_mtx);
    wait_for(&q_exited, 2);
    CHECK("condition variable", q_sum == 210 + 500 && q_exited == 2 && q_taken[0] + q_taken[1] == 25,
          "25 items, consumers took %d and %d, sum %d", q_taken[0], q_taken[1], q_sum);
}

/* ---- semaphore ---------------------------------------------------------------------- */

static sem_t sem2, sem_go;
static volatile int sem_inside, sem_max, sem_done, sem_woke;

static void *sem_worker(void *arg)
{
    (void)arg;
    sem_wait(&sem2);
    uint64_t d = irq_save();
    if (++sem_inside > sem_max)
        sem_max = sem_inside;
    irq_restore(d);
    delay(3);
    d = irq_save();
    sem_inside--;
    irq_restore(d);
    sem_post(&sem2);
    sem_done++;
    return 0;
}

static void *sem_waiter(void *arg)
{
    (void)arg;
    sem_wait(&sem_go);
    sem_woke = 1;
    return 0;
}

static void t_semaphore(void)
{
    sem_init(&sem2, 0, 2);
    for (int i = 0; i < 5; i++)
        nsk_spawn(sem_worker, 0, 12, SCHED_RR, "sem-worker", 0, 0, 0);
    wait_for(&sem_done, 5);

    sem_init(&sem_go, 0, 0);
    nsk_spawn(sem_waiter, 0, 12, SCHED_RR, "sem-waiter", 0, 0, 0);
    delay(2);
    int early = sem_woke;
    sem_post(&sem_go);
    delay(2);
    CHECK("semaphore", sem_max == 2 && sem_done == 5 && sem2.__count == 2 && !early && sem_woke,
          "at most %d of 5 threads inside at once; post woke a waiter", sem_max);
}

void unit_tests(void)
{
    kprintf("  -- unit tests --\n");
    t_format();
    t_string();
    t_alloc();
    t_ifs();
    t_errors();
    t_msg_edges();
    t_send_order();
    t_msg_info();
    t_files();
    t_info();
    t_pulse_queue();
    t_policies();
    t_schedset();
    t_time();
    t_join();
    t_mutex();
    t_inheritance();
    t_condvar();
    t_semaphore();
    kprintf("  -- end of unit tests --\n");
}
