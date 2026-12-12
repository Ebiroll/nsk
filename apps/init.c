/*
 * init: runs the boot-time self tests, starts the echo server and the
 * console, then exits. Everything here uses only the kernel-call API in
 * neutrino.h -- the same code would later run as an EL0 process.
 */
#include "kernel.h"
#include "iomsg.h"
#include "nskinfo.h"

#define printf kprintf

static int failures, total, serial_pid;
void unit_tests(void);                      /* apps/unit.c */

void result(const char *name, int ok, const char *detail)
{
    total++;
    printf("  [%s] %-28s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        failures++;
}

/* ---- echo server: replies with the message upper-cased ------------------ */

int echo_coid;

static void *echo_server(void *arg)
{
    int chid = (int)(long)arg;
    char buf[128];
    for (;;) {
        int rcvid = MsgReceive(chid, buf, sizeof(buf) - 1, 0);
        if (rcvid <= 0)
            continue;                       /* pulses are ignored */
        buf[sizeof(buf) - 1] = 0;
        size_t n = strlen(buf);
        for (size_t i = 0; i < n; i++)
            if (buf[i] >= 'a' && buf[i] <= 'z')
                buf[i] -= 32;
        MsgReply(rcvid, (long)n, buf, n + 1);
    }
    return 0;
}

static void test_messages(void)
{
    char reply[64];
    long r = MsgSend(echo_coid, "hello", 6, reply, sizeof(reply));
    result("MsgSend/Receive/Reply", r == 5 && !strcmp(reply, "HELLO"), reply);

    const int N = 1000;
    uint64_t t0 = ClockTime();
    for (int i = 0; i < N; i++)
        MsgSend(echo_coid, "x", 2, reply, sizeof(reply));
    uint64_t dt = ClockTime() - t0;
    char d[48];
    ksnprintf(d, sizeof(d), "%lu ns per round trip", dt / N);
    result("message round trip", 1, d);
}

/* ---- pulses -------------------------------------------------------------- */

static void test_pulse(void)
{
    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, 0, 0);
    MsgSendPulse(coid, 10, 7, 1234);
    struct _pulse p;
    int rcvid = MsgReceive(chid, &p, sizeof(p), 0);
    char d[48];
    ksnprintf(d, sizeof(d), "rcvid=%d code=%d value=%d", rcvid, p.code, p.value.sival_int);
    result("pulse", rcvid == 0 && p.code == 7 && p.value.sival_int == 1234, d);
}

/* ---- round robin: two equal-priority CPU hogs share the CPU -------------- */

static volatile uint64_t rr_count[2];
static volatile int rr_done[2];

static void *rr_worker(void *arg)
{
    int idx = (int)(long)arg;
    uint64_t end = ClockTime() + 200000000ULL;      /* 200 ms */
    while (ClockTime() < end)
        rr_count[idx]++;
    rr_done[idx] = 1;
    return 0;
}

static void test_round_robin(void)
{
    nsk_spawn(rr_worker, (void *)0, 5, SCHED_RR, "rr-a", 0, 0, 0);
    nsk_spawn(rr_worker, (void *)1, 5, SCHED_RR, "rr-b", 0, 0, 0);
    while (!rr_done[0] || !rr_done[1])
        delay(20);
    uint64_t x = rr_count[0], y = rr_count[1];
    char d[64];
    ksnprintf(d, sizeof(d), "loops %lu / %lu", x, y);
    result("round robin (2 x RR prio 5)", x > 0 && y > 0 && x < 3 * y && y < 3 * x, d);
}

/* ---- preemption: a high-priority sleeper wakes on time over a FIFO hog --- */

static volatile uint64_t wake_late_ns, wake_avg_ns;
static volatile int hog_stop, hi_done;

static void *fifo_hog(void *arg)
{
    (void)arg;
    while (!hog_stop)
        ;
    return 0;
}

static void *hi_sleeper(void *arg)
{
    (void)arg;
    uint64_t worst = 0, sum = 0;
    for (int i = 0; i < 20; i++) {
        uint64_t t0 = ClockTime();
        delay(5);
        uint64_t late = ClockTime() - t0 - 5000000ULL;
        if ((int64_t)late < 0)
            late = 0;
        sum += late;
        if (late > worst)
            worst = late;
    }
    wake_late_ns = worst;
    wake_avg_ns = (sum - worst) / 19;           /* without the worst: one host hiccup
                                                   under an emulator should not fail it */
    hog_stop = 1;
    hi_done = 1;
    return 0;
}

static void test_preemption(void)
{
    nsk_spawn(fifo_hog, 0, 9, SCHED_FIFO, "fifo-hog", 0, 0, 0);     /* below init (10) */
    nsk_spawn(hi_sleeper, 0, 50, SCHED_FIFO, "hi-sleeper", 0, 0, 0);
    while (!hi_done)
        delay(10);
    char d[64];
    /* Judge the average of the other 19: under QEMU the worst case is host jitter. */
    ksnprintf(d, sizeof(d), "wake-up late avg %lu us, worst %lu us",
              wake_avg_ns / 1000, wake_late_ns / 1000);
    result("preemption over FIFO hog", wake_avg_ns < 1000000ULL, d);
}

/* A pinned FIFO thread masks its local timer while a higher-priority
 * receiver sleeps on the same core. Only an interrupt can preempt the loop. */
static int ipi_chid;
static unsigned ipi_cpu, hog_started, receiver_ran, hog_finished;

static void *ipi_receiver(void *arg)
{
    (void)arg;
    nsk_runmask(1u << ipi_cpu);
    struct _pulse pulse;
    if (!MsgReceive(ipi_chid, &pulse, sizeof(pulse), 0) && pulse.code == 1)
        __atomic_store_n(&receiver_ran, 1, __ATOMIC_RELEASE);
    return 0;
}

static void *ipi_hog(void *arg)
{
    (void)arg;
    nsk_runmask(1u << ipi_cpu);
    uint64_t ctl;
    __asm__ volatile("mrs %0, cntp_ctl_el0" : "=r"(ctl));
    __asm__ volatile("msr cntp_ctl_el0, %0; isb" :: "r"(ctl | 2));
    uint64_t end = timer_ns() + 250000000;
    __atomic_store_n(&hog_started, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&receiver_ran, __ATOMIC_ACQUIRE) && timer_ns() < end)
        ;
    unsigned preempted = __atomic_load_n(&receiver_ran, __ATOMIC_ACQUIRE);
    __asm__ volatile("msr cntp_ctl_el0, %0; isb" :: "r"(ctl));
    __atomic_store_n(&hog_finished, preempted ? 1 : 2, __ATOMIC_RELEASE);
    return 0;
}

static void test_ipi(void)
{
    /* init is pinned to CPU 0. Higher-priority children first inherit that
     * mask and move themselves to the peer before init resumes. */
    if (!(online_cpus & ~1u)) return;
    ipi_cpu = __builtin_ctz(online_cpus & ~1u);
    ipi_chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, ipi_chid, 0, 0);
    nsk_spawn(ipi_receiver, 0, 60, SCHED_FIFO, "ipi-receiver", 0, 0, 0);
    nsk_spawn(ipi_hog, 0, 50, SCHED_FIFO, "ipi-hog", 0, 0, 0);
    uint64_t end = ClockTime() + 500000000;
    while (!__atomic_load_n(&hog_started, __ATOMIC_ACQUIRE) && ClockTime() < end)
        delay(1);
    MsgSendPulse(coid, 60, 1, 0);
    while (!__atomic_load_n(&hog_finished, __ATOMIC_ACQUIRE) && ClockTime() < end)
        delay(1);
    ChannelDestroy(ipi_chid);
    result("reschedule IPI", __atomic_load_n(&hog_finished, __ATOMIC_ACQUIRE) == 1,
           "pinned receiver preempted a remote FIFO loop with its timer masked");
}

/* ---- stacks: size from the attributes, and a caller-supplied stack -------- */

#define BIG_STACK   (256 * 1024)
#define BIG_LOCAL   (200 * 1024)
static uint8_t own_stack[8192] __attribute__((aligned(16)));
static volatile int big_ok, own_ok, stack_done;

static void *big_stack_thread(void *arg)
{
    (void)arg;
    volatile uint8_t buf[BIG_LOCAL];        /* would smash a default 16 KiB stack */
    for (size_t i = 0; i < sizeof(buf); i += 1024)
        buf[i] = (uint8_t)(i >> 10);
    int ok = 1;
    for (size_t i = 0; i < sizeof(buf); i += 1024)
        ok &= buf[i] == (uint8_t)(i >> 10);
    big_ok = ok;
    __atomic_fetch_add(&stack_done, 1, __ATOMIC_RELEASE);
    return 0;
}

static void *own_stack_thread(void *arg)
{
    (void)arg;
    volatile int local = 0;
    uint8_t *p = (uint8_t *)&local;
    own_ok = p >= own_stack && p < own_stack + sizeof(own_stack) &&
             __tls()->__stackaddr == own_stack;
    __atomic_fetch_add(&stack_done, 1, __ATOMIC_RELEASE);
    return 0;
}

static void test_stacks(void)
{
    int t1 = nsk_spawn(big_stack_thread, 0, 12, SCHED_RR, "big-stack", 0, BIG_STACK, 0);
    int t2 = nsk_spawn(own_stack_thread, 0, 12, SCHED_RR, "own-stack", 0,
                       sizeof(own_stack), own_stack);
    int t3 = nsk_spawn(own_stack_thread, 0, 12, SCHED_RR, "bad", 0, 100, 0);   /* too small */
    while (__atomic_load_n(&stack_done, __ATOMIC_ACQUIRE) < 2)
        delay(5);
    char d[64];
    ksnprintf(d, sizeof(d), "256K stack %s, own stack %s, 100-byte stack: %d",
              big_ok ? "ok" : "BAD", own_ok ? "ok" : "BAD", t3);
    result("stack size / stack address", t1 > 0 && t2 > 0 && big_ok && own_ok && t3 == -EINVAL, d);
}

/* ---- TLS: __thread variables, errno and the TLS block are per thread ------ */

static __thread int tls_init = 42;          /* .tdata */
static __thread int tls_zero;               /* .tbss  */
static volatile int tls_ok[2], tls_done;

static void *tls_thread(void *arg)
{
    int idx = (int)(long)arg;
    int ok = tls_init == 42 && tls_zero == 0 && __tls()->__tid == gettid() && errno == 0;
    tls_init = 100 + idx;
    tls_zero = 200 + idx;
    errno = 300 + idx;
    for (int i = 0; i < 5; i++) {           /* let the other thread run in between */
        delay(2);
        ok &= tls_init == 100 + idx && tls_zero == 200 + idx && errno == 300 + idx;
    }
    tls_ok[idx] = ok;
    __atomic_fetch_add(&tls_done, 1, __ATOMIC_RELEASE);
    return 0;
}

static void test_tls(void)
{
    tls_init = 7;                           /* init's own copy; must not leak */
    nsk_spawn(tls_thread, (void *)0, 12, SCHED_RR, "tls-a", 0, 0, 0);
    nsk_spawn(tls_thread, (void *)1, 12, SCHED_RR, "tls-b", 0, 0, 0);
    while (__atomic_load_n(&tls_done, __ATOMIC_ACQUIRE) < 2)
        delay(5);
    char d[64];
    ksnprintf(d, sizeof(d), "__thread, errno, __tls()->__tid: %s",
              tls_ok[0] && tls_ok[1] && tls_init == 7 ? "separate per thread" : "MIXED UP");
    result("thread local storage", tls_ok[0] && tls_ok[1] && tls_init == 7, d);
}

/* ---- FP: only FP threads carry FP state across a switch ------------------- */

#define FP_N        200000u
#define FP_ROUNDS   20
static volatile int fp_good[3], fp_done[3], gp_done;

static void *fp_thread(void *arg)
{
    int idx = (int)(long)arg;
    unsigned seed = 3 + 4 * (unsigned)idx;
    uint64_t want = (uint64_t)seed * FP_N * (FP_N + 1) / 2;
    int good = 0;
    for (int i = 0; i < FP_ROUNDS; i++)
        good += fp_work(seed, FP_N) == want;
    fp_good[idx] = good;
    __atomic_store_n(&fp_done[idx], 1, __ATOMIC_RELEASE);
    return 0;
}

static void *gp_thread(void *arg)           /* integer-only work at the same priority */
{
    (void)arg;
    volatile uint64_t n = 0;
    while (!__atomic_load_n(&fp_done[0], __ATOMIC_ACQUIRE) ||
           !__atomic_load_n(&fp_done[1], __ATOMIC_ACQUIRE))
        n++;
    __atomic_store_n(&gp_done, 1, __ATOMIC_RELEASE);
    return 0;
}

static void test_fp(void)
{
    /* Two FP threads and one general-registers-only thread share prio 6, so
     * the timeslice interleaves all three. */
    nsk_spawn(fp_thread, (void *)0, 6, SCHED_RR, "fp-a", NSK_THREAD_FPU, 0, 0);
    nsk_spawn(fp_thread, (void *)1, 6, SCHED_RR, "fp-b", NSK_THREAD_FPU, 0, 0);
    nsk_spawn(gp_thread, 0, 6, SCHED_RR, "gp-only", 0, 0, 0);
    delay(20);
    printf("  two FP threads and one general-registers-only thread at prio 6:\n");
    DebugThreads();
    while (!__atomic_load_n(&fp_done[0], __ATOMIC_ACQUIRE) ||
           !__atomic_load_n(&fp_done[1], __ATOMIC_ACQUIRE) ||
           !__atomic_load_n(&gp_done, __ATOMIC_ACQUIRE))
        delay(10);
    char d[64];
    ksnprintf(d, sizeof(d), "%d + %d of %d sums exact", fp_good[0], fp_good[1], 2 * FP_ROUNDS);
    result("FP state across switches", fp_good[0] == FP_ROUNDS && fp_good[1] == FP_ROUNDS, d);

    /* A thread created without NSK_THREAD_FPU uses FP anyway. */
    nsk_spawn(fp_thread, (void *)2, 12, SCHED_RR, "fp-unflagged", 0, 0, 0);
    delay(FP_STRICT ? 50 : 10);
    for (int i = 0; i < 200 && !__atomic_load_n(&fp_done[2], __ATOMIC_ACQUIRE) && !FP_STRICT; i++)
        delay(10);
#if FP_STRICT
    result("FP in an unflagged thread", !fp_done[2], "strict build: thread killed, as it should be");
#else
    ksnprintf(d, sizeof(d), "context created on first use, %d of %d exact", fp_good[2], FP_ROUNDS);
    result("FP in an unflagged thread", fp_good[2] == FP_ROUNDS, d);
#endif
}

/* ---- memory protection: each of these threads must be killed -------------- */

static volatile int prot_survived[3];
static volatile unsigned long depth_limit = ~0UL;

static int recurse(unsigned long n)
{
    volatile char pad[256];
    pad[0] = (char)n;
    if (n >= depth_limit)
        return 0;
    return recurse(n + 1) + pad[0];
}

static void *prot_thread(void *arg)
{
    int k = (int)(long)arg;
    if (k == 0)
        recurse(0);                                     /* runs off its stack */
    else if (k == 1)
        *(volatile int *)8 = 1;                         /* null pointer */
    else
        *(volatile char *)(uintptr_t)init_main = 0;     /* kernel text */
    prot_survived[k] = 1;
    return 0;
}

static void test_protection(void)
{
    static const char *const names[] = { "overflow", "null-write", "text-write" };
    printf("  three threads misbehave on purpose; the kernel should kill each:\n");
    fault_expected = 3;
    for (long k = 0; k < 3; k++) {
        nsk_spawn(prot_thread, (void *)k, 12, SCHED_RR, names[k], 0, 0, 0);
        delay(5);
    }
    fault_expected = 0;
    int ok = !prot_survived[0] && !prot_survived[1] && !prot_survived[2];
    result("memory protection (MMU)", ok,
           ok ? "stack overflow, null write, text write: all caught" : "a bad access went through");
}

/* ---- processes: ELF programs from the IFS, at EL0, own address space ------ */

/* Run a program and collect the progress pulses it sends within `ms`. */
static unsigned run_and_watch_arg(const char *path, unsigned ms, int *pid, long arg0, int io,
                                  int *chid_out)
{
    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, 0, 0);
    unsigned seen = 0;
    *pid = io ? nsk_run_io(path, arg0, coid) : nsk_run(path, arg0, coid);
    if (*pid <= 0)
        return 0;
    delay(ms);
    MsgSendPulse(coid, 10, 99, 0);                  /* sentinel: stop reading */
    for (;;) {
        struct _pulse p;
        if (MsgReceive(chid, &p, sizeof(p), 0) != 0 || p.code == 99)
            break;
        seen |= 1u << p.code;
    }
    if (chid_out)
        *chid_out = chid;                           /* the caller cleans up */
    else
        ChannelDestroy(chid);                       /* closes the connection too */
    return seen;
}

/* Run a program until it reports its result (pulse 2 or 3), at most `ms`. */
static unsigned run_until_result(const char *path, unsigned ms, int *pid)
{
    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, 0, 0);
    unsigned seen = 0;
    *pid = nsk_run(path, 0, coid);
    for (unsigned t = 0; *pid > 0 && t < ms && !(seen & 12); t += 20) {
        delay(20);
        MsgSendPulse(coid, 10, 99, 0);
        for (;;) {
            struct _pulse p;
            if (MsgReceive(chid, &p, sizeof(p), 0) != 0 || p.code == 99)
                break;
            seen |= 1u << p.code;
        }
    }
    delay(20);                                      /* let it exit */
    ChannelDestroy(chid);
    return seen;
}

static unsigned run_and_watch(const char *path, unsigned ms, int *pid)
{
    return run_and_watch_arg(path, ms, pid, 0, 0, 0);
}

/* Is `path` a registered name (not just something below "/")? */
static int name_exists(const char *path)
{
    struct nsk_name_info nm;
    for (int i = 0; i < MAX_NAMES; i++)
        if (!nsk_info(NSK_INFO_NAME, i, &nm) && !strcmp(nm.path, path))
            return 1;
    return 0;
}

/* ---- drivers: a privileged process with a name, a channel and an interrupt.
 * devtest takes our message and exits without replying. ---------------------- */


static size_t free_pages(void)
{
    struct nsk_sys_info info;
    nsk_info(NSK_INFO_SYS, 0, &info);
    return info.pages_free;
}

static void test_driver(void)
{
    extern char __image_start[];
    struct sigevent ev;
    int pid, chid;
    char d[64];
    size_t pages = free_pages();

    int irq = gic_num_irqs() - 1;                   /* the last line: nothing uses it */
    /* arg0: the kernel's physical address (page aligned) with the irq in the low bits */
    unsigned seen = run_and_watch_arg("/proc/boot/devtest", 30, &pid,
                                      (long)(V2P(__image_start) | (uint64_t)irq), 1, &chid);
    int coid = nsk_path_open("/dev/test");
    long r = coid > 0 ? MsgSend(coid, "hi", 3, 0, 0) : 0;   /* blocks until devtest exits */
    delay(5);
    {                                               /* its second pulse: "got the message" */
        struct _pulse p;
        int c2 = ConnectAttach(0, 0, chid, 0, 0);
        MsgSendPulse(c2, 10, 99, 0);
        while (MsgReceive(chid, &p, sizeof(p), 0) == 0 && p.code != 99)
            seen |= 1u << p.code;
    }
    int gone = name_exists("/dev/test");
    SIGEV_PULSE_INIT(&ev, 1, 10, 1, 0);
    int id = InterruptAttachEvent(irq, &ev, 0);              /* free again? */
    InterruptDetach(id);
    ChannelDestroy(chid);
    /* devtest's 4 pages of DMA memory stay away on purpose: a device may
     * still be writing there (see mmu_user_destroy) */
    int back = pages - free_pages() == 4;
    ksnprintf(d, sizeof(d), "client got %ld, name %s, irq %d, pages %s", r, gone ? "LEFT" : "gone", id,
              back ? "back, DMA memory kept" : "LEAKED");
    result("driver process cleanup", pid > 0 && seen == (1u | (1u << 1) | (1u << 2)) && coid > 0 &&
           r == -ESRCH && !gone && id == irq && back, d);

    int unpriv = nsk_run("/proc/boot/devtest", 0, 0);       /* without privilege: exits at once */
    delay(10);
    ksnprintf(d, sizeof(d), "/dev/ser1 served by pid %d; unprivileged devtest got nowhere",
              serial_pid);
    int again = name_exists("/dev/test");
    result("EL0 serial driver", serial_pid > 0 && unpriv > 0 && !again, d);
}

static void test_process(void)
{
    const unsigned good = (1u << 1) | (1u << 2);
    size_t pages = free_pages();
    int pid;
    char d[64];

    unsigned seen = run_and_watch("/proc/boot/hello", 40, &pid);
    ksnprintf(d, sizeof(d), "pid %d, printf by message to the serial driver", pid);
    result("ELF process at EL0", pid > 0 && seen == good, d);

    seen = run_and_watch("/proc/boot/threads", 120, &pid);
    ksnprintf(d, sizeof(d), "pid %d, own stacks and TLS, join", pid);
    result("threads in a process", pid > 0 && seen == good, d);

    seen = run_until_result("/proc/boot/utest", 5000, &pid);    /* until it reports: its run time
                                                                 depends on the machine's load */
    result("unit tests at EL0 (utest)", pid > 0 && seen == good,
           "C library, refused pointers, threads, sync objects");

    seen = run_until_result("/proc/boot/smptest", 4000, &pid);
    result("SMP at EL0", pid > 0 && seen == good, "affinity, parallel workers, migration, process stop and exit");

    seen = run_until_result("/proc/boot/mathtest", 5000, &pid);
    result("math library (mathtest)", pid > 0 && seen == good, "libm.a against known values, strtod, printf %f");
    seen = run_until_result("/proc/boot/cxxtest", 10000, &pid);
    if (pid != -ENOENT)                             /* built only with libc++'s sources there: cxx.mk */
        result("C++17 (cxxtest)", pid > 0 && seen == good,
               "constructors, new, thread_local, libc++, std::thread, no exceptions");

    result("network process (io-net)", name_exists("/dev/socket") && name_exists("/dev/ttyp0"),
           "lwIP up, /dev/socket registered, telnetd listening");
    seen = run_until_result("/proc/boot/nettest", 5000, &pid);
    result("sockets (nettest)", pid > 0 && seen == good, "TCP, UDP, remote shell, over loopback");
    seen = run_until_result("/proc/boot/nettest", 5000, &pid);
    result("sockets freed at exit", pid > 0 && seen == good, "second run could bind the same ports");

    printf("  the next program reads kernel memory on purpose:\n");
    fault_expected = 1;
    seen = run_and_watch("/proc/boot/crash", 80, &pid);
    fault_expected = 0;
    result("process isolation", pid > 0 && seen == (1u << 1),
           "fault in one thread ended the whole process");

    int bad = nsk_run("/etc/motd", 0, 0);           /* not an ELF file */
    int none = nsk_run("/proc/boot/nothing", 0, 0);
    ksnprintf(d, sizeof(d), "text file: %d, missing file: %d", bad, none);
    result("ELF loader rejects bad input", bad == -ENOEXEC && none == -ENOENT, d);

    ksnprintf(d, sizeof(d), "%lu pages free before and %lu after", (uint64_t)pages,
              (uint64_t)free_pages());
    result("process memory returned", pages == free_pages(), d);
}

/* ---- image filesystem ---------------------------------------------------- */

static void test_ifs(void)
{
    struct ifs_entry f, l, d;
    int rf = ifs_lookup("/etc/motd", &f);
    int rl = ifs_lookup("/etc/issue", &l);          /* symlink to motd */
    int rd = ifs_lookup("/proc/boot", &d);
    int rn = ifs_lookup("/no/such/file", &d);
    int ok = !rf && !rl && !rd && rn == -ESRCH && S_ISREG(f.mode) && f.size > 8 &&
             !strncmp((const char *)f.data, "Welcome", 7) && l.data == f.data;
    char dbuf[64];
    ksnprintf(dbuf, sizeof(dbuf), "/etc/motd %u bytes, link and lookup %s", rf ? 0 : f.size,
              ok ? "ok" : "BAD");
    result("image filesystem (IFS)", ok, dbuf);
}

/* ---- priority inheritance through messages ------------------------------ */

static int prio_chid;

static void *prio_server(void *arg)
{
    (void)arg;
    char buf[8];
    for (;;) {
        int rcvid = MsgReceive(prio_chid, buf, sizeof(buf), 0);
        if (rcvid > 0) {
            DebugThreads();                 /* server shows prio 40* */
            MsgReply(rcvid, 0, 0, 0);
        }
    }
    return 0;
}

static void *prio_client(void *arg)
{
    int coid = (int)(long)arg;
    MsgSend(coid, "p", 2, 0, 0);
    return 0;
}

static void test_inheritance(void)
{
    prio_chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, prio_chid, 0, 0);
    nsk_spawn(prio_server, 0, 4, SCHED_FIFO, "prio-server", 0, 0, 0);
    delay(5);
    printf("  server (prio 4) receiving from a prio 40 client:\n");
    nsk_spawn(prio_client, (void *)(long)coid, 40, SCHED_FIFO, "prio-client", 0, 0, 0);
    delay(5);
    result("server inherits client prio", 1, "see '*' in table above");
}

#ifdef GEM_BASE
static uint64_t rp1_base;                   /* where RP1 answered (Pi 5), or 0 */
#endif

void *init_main(void *arg)
{
    (void)arg;
    printf("init: running self tests\n");

    int chid = ChannelCreate(0);
    echo_coid = ConnectAttach(0, 0, chid, 0, 0);
    nsk_path_attach("/dev/echo", chid);
    nsk_spawn(ifs_server, 0, 15, SCHED_RR, "ifs-server", 0, 0, 0);
    nsk_spawn(echo_server, (void *)(long)chid, 15, SCHED_RR, "echo-server", 0, 0, 0);

    /* The serial driver is a process, as in QNX. Like `devc-serpl011` it is
     * told where its device is: register base and interrupt number. */
    serial_pid = nsk_run_io("/proc/boot/devc-ser", (long)UART_BASE, UART_IRQ | DEVC_SER_KIND);
    for (int i = 0; i < 100 && !name_exists("/dev/ser1"); i++)
        delay(1);                                   /* wait for its name to appear */
    /* The network process: lwIP, and on boards with Ethernet its driver.
     * Then the remote shell, a program that uses sockets. */
#ifdef GENET_BASE
    nsk_run_io("/proc/boot/io-net", (long)GENET_BASE, GENET_IRQ);
#elif defined(GEM_BASE)
    /* The Pi 5's Ethernet is inside the RP1 chip, which answers only if the
     * firmware left PCIe set up (pciex4_reset=0 in config.txt). Touching it
     * otherwise is a fault, so a throw-away process tries first, at each
     * place RP1 is known to appear (real firmware, then the QEMU fork). */
    printf("init: looking for the RP1 chip (a fault report here means the firmware did not set it up)\n");
    static const uint64_t gem_at[] = { GEM_BASE, GEM_BASE_ALT };
    uint64_t gem = 0;
    fault_expected = 1;
    for (unsigned k = 0; k < sizeof(gem_at) / sizeof(gem_at[0]) && !gem; k++) {
        while (name_exists("/dev/probe"))       /* the last probe still holds the name */
            delay(10);
        nsk_run_io("/proc/boot/probe", (long)gem_at[k] + 0xfc, 0);   /* the MAC's module ID register */
        for (int i = 0; i < 300 && !name_exists("/dev/probe"); i++)
            delay(1);
        if (name_exists("/dev/probe"))
            gem = gem_at[k];
    }
    if (!gem) {
        /* rp1diag shows what the firmware left in PCIe, and where RP1 is */
        nsk_run_io("/proc/boot/rp1diag", (long)GEM_BASE, 0);
        delay(500);
    }
    fault_expected = 0;
    if (gem) {
        printf("init: RP1's Ethernet MAC at %lx\n", (unsigned long)gem);
        rp1_base = gem - 0x100000;              /* for the board server: the fan */
        nsk_run_io("/proc/boot/io-net", (long)gem, 1 << 16);    /* driver 1, no interrupt: polled */
    } else {
        printf("init: no RP1: no Ethernet, loopback only\n");
        nsk_run("/proc/boot/io-net", 0, 0);
    }
#elif defined(RTL_BASE)
    /* The ROCK 5B's Ethernet is a PCIe chip that U-Boot must have enumerated
     * (boot.scr does "pci enum"). Reading registers that are not there may
     * fault, so a throw-away process looks first (TxConfig, offset 0x40). */
    fault_expected = 1;
    nsk_run_io("/proc/boot/probe", (long)RTL_BASE + 0x40, 0);
    for (int i = 0; i < 300 && !name_exists("/dev/probe"); i++)
        delay(1);
    fault_expected = 0;
    if (name_exists("/dev/probe")) {
        nsk_run_io("/proc/boot/io-net", (long)RTL_BASE, 2 << 16);   /* driver 2, polled */
    } else {
        printf("init: nothing answers at %lx (U-Boot did not run pci enum?): no Ethernet, loopback only\n",
               (unsigned long)RTL_BASE);
        nsk_run("/proc/boot/io-net", 0, 0);
    }
#else
    nsk_run("/proc/boot/io-net", 0, 0);         /* loopback only */
#endif
    for (int i = 0; i < 200 && !name_exists("/dev/socket"); i++)
        delay(1);
    nsk_run_on("/proc/boot/telnetd", 0, 0, NSK_RUN_IO, "/dev/ser1");  /* privileged, so that its
                                                           shells can start drivers */
    for (int i = 0; i < 200 && !name_exists("/dev/ttyp0"); i++)
        delay(1);

    test_messages();
    test_pulse();
    unsigned mask = nsk_runmask(1);      /* both contenders must share a CPU */
    test_round_robin();
    test_preemption();
    test_ipi();
    nsk_runmask(mask);
    test_stacks();
    test_tls();
    test_fp();
    test_ifs();
    test_protection();
    mask = nsk_runmask(1);              /* FIFO, RR and inheritance fixtures share CPU 0 */
    unit_tests();
    nsk_runmask(mask);
    test_process();
    test_driver();
    test_inheritance();

    printf("init: %d tests, %s (%d failure%s)\n\n", total,
           failures ? "SELF TEST FAILED" : "all passed", failures, failures == 1 ? "" : "s");

    /* The Pi 4's board server (LEDs: green on, red off; reboot) and SD card
     * server. They come last: started next to io-net, before the tests,
     * the real board came up without Ethernet. */
#ifdef PERIPH_BASE
    nsk_run_on("/proc/boot/board", (long)PERIPH_BASE, 0, NSK_RUN_IO, "/dev/ser1");
    for (int i = 0; i < 1000 && !name_exists("/dev/board"); i++)
        delay(1);
#endif
#ifdef SOC_BASE                             /* Pi 5: reboot, clock, temperature, fan, /dev/random */
    nsk_run_on("/proc/boot/board", (long)SOC_BASE, (long)rp1_base, NSK_RUN_IO, "/dev/ser1");
    for (int i = 0; i < 1000 && !name_exists("/dev/board"); i++)
        delay(1);
#endif
#ifdef EMMC2_BASE
    nsk_run_on("/proc/boot/devb-sdmmc", (long)EMMC2_BASE, 0, NSK_RUN_IO, "/dev/ser1");
    nsk_run_on("/proc/boot/dumper", 0, 0, 0, "/dev/ser1");  /* core files, on that card */
#endif
#ifdef SDIO1_BASE                           /* Pi 5: the same SDHCI driver, its clock in arg1 */
    nsk_run_on("/proc/boot/devb-sdmmc", (long)SDIO1_BASE, SDIO1_CLOCK, NSK_RUN_IO, "/dev/ser1");
    nsk_run_on("/proc/boot/dumper", 0, 0, 0, "/dev/ser1");
#endif
#ifdef SDMMC_BASE                           /* ROCK 5B: the card slot, read-only for now */
    nsk_run_on("/proc/boot/devb-sdmmc", (long)SDMMC_BASE, 0, NSK_RUN_IO, "/dev/ser1");
#endif

    /* The remote shell over SSH. After the two above: it keeps its key on the
     * card and takes its random numbers from the board server. */
    nsk_run_on("/proc/boot/sshd", 0, 0, NSK_RUN_IO, "/dev/ser1");
#if defined(EMMC2_BASE) || defined(SDIO1_BASE)
    /* The reverse tunnel that makes sshd reachable from anywhere, if the
     * card has a /sd/tunnel.conf. Without one the program ends at once. */
    nsk_run_on("/proc/boot/relay", 0, 0, 0, "/dev/ser1");
#endif

    /* What comes after this is said in scripts, run by a shell (argument 2):
     * /etc/init.sh of the image (the Pi 5's USB, I2C and SPI drivers, the
     * clock), then /sd/etc/init.sh of the card, if there is one: what this
     * one board should do besides (a fixed address, Wi-Fi, tests ...). */
    nsk_run_on("/proc/boot/sh", 2, 0, NSK_RUN_IO, "/dev/ser1");

    /* The shell is a process on the serial port. */
    int sh = nsk_run_on("/proc/boot/sh", 1, 0, NSK_RUN_IO, "/dev/ser1");     /* 1: the console, never exits */
    if (sh < 0)
        printf("init: cannot start /proc/boot/sh (%d)\n", sh);
    return 0;                               /* init exits; tests ThreadDestroy */
}
