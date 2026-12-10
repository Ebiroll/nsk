/* EL0 regressions for affinity, migration, and stopping a running process. */
#ifdef __USAGE
%C - SMP tests at EL0: affinity, migration, stopping a running process

%C
#endif
#include <pthread.h>
#include <stdio.h>
#include <nsk.h>

static unsigned all, arrived;
static __thread int tls_cookie;
static volatile unsigned long heartbeat;
static volatile int bad_tid;

static int rendezvous(unsigned cpu)
{
    if (nsk_cpu() != (int)cpu) return 0;
    __atomic_fetch_or(&arrived, 1u << cpu, __ATOMIC_ACQ_REL);
    uint64_t deadline = ClockTime() + 500000000;
    while (__atomic_load_n(&arrived, __ATOMIC_ACQUIRE) != all)
        if (ClockTime() >= deadline) return 0;
    return 1;
}

static void *pinned(void *arg)
{
    unsigned cpu = (unsigned)(long)arg;
    /* Inherit CPU 0, then migrate to the requested CPU. */
    return (void *)(long)(nsk_runmask(1u << cpu) == 1 && rendezvous(cpu));
}

static int parallel(void)
{
    pthread_attr_t a = { .__policy = SCHED_FIFO };
    pthread_t workers[32] = {0};
    int ok = 1;
    a.__param.sched_priority = 25;
    for (unsigned i = 1; i < 32; i++)
        if ((all & (1u << i)) && pthread_create(&workers[i], &a, pinned, (void *)(long)i))
            ok = 0;
    ok &= rendezvous(0);
    for (unsigned i = 1; i < 32; i++) {
        if (!workers[i]) continue;
        void *v = 0;
        ok &= !pthread_join(workers[i], &v) && (long)v == 1;
    }
    return ok;
}

static void *migrate(void *arg)
{
    (void)arg;
    int tid = gettid();
    tls_cookie = tid + 123;
    for (unsigned round = 0; round < 8; round++)
        for (unsigned i = 0; i < 32; i++) {
            if (!(all & (1u << i))) continue;
            uint64_t want = 0xe7abc01234560000UL + (round << 8) + i, got;
            /* The syscall wrapper is inline, and the rest of this TU is
             * compiled general-registers-only. Keep d31 live across SVC. */
            __asm__ volatile(".arch_extension fp\n fmov d31, %0" :: "r"(want) : "v31");
            int prev = nsk_runmask(1u << i);
            __asm__ volatile(".arch_extension fp\n fmov %0, d31" : "=r"(got));
            if (prev <= 0 || got != want || nsk_cpu() != (int)i ||
                tls_cookie != tid + 123 || pthread_self() != tid)
                return 0;
        }
    return (void *)1;
}

static void target(int note)
{
    unsigned mask = nsk_runmask(0);
    nsk_runmask(1u << (31 - __builtin_clz(mask)));
    int tid = gettid();
    MsgSendPulse(note, 10, 1, tid);
    for (;;) {
        if (gettid() != tid) bad_tid = 1;
        heartbeat++;
    }
}

static int read_target(int pid, const volatile void *addr, void *out, size_t n)
{
    return !nsk_debug(NSK_DBG_READ, pid, (long)addr, (long)out, n);
}

static int stop_resume_kill(void)
{
    int ch = ChannelCreate(0), note = ConnectAttach(0, 0, ch, 0, 0);
    int pid = nsk_run("/proc/boot/smptest", 1, note);
    struct _pulse pulse;
    int ok = pid > 0 && MsgReceive(ch, &pulse, sizeof(pulse), 0) == 0 && pulse.code == 1;
    unsigned long previous = 0;
    for (int i = 0; ok && i < 8; i++) {
        struct nsk_dbg_regs regs;
        unsigned long a, b;
        int bad;
        delay(3);
        ok = !nsk_debug(NSK_DBG_STOP, pid, 0, 0, 0) &&
             !nsk_debug(NSK_DBG_GETREGS, pid, pulse.value.sival_int, (long)&regs, 0) &&
             read_target(pid, &heartbeat, &a, sizeof(a)) && a > previous;
        delay(2);
        ok = ok && read_target(pid, &heartbeat, &b, sizeof(b)) && a == b &&
             read_target(pid, &bad_tid, &bad, sizeof(bad)) && !bad &&
             !nsk_debug(NSK_DBG_CONT, pid, 0, 0, 0);
        if (ok) previous = a;
    }
    delay(2);
    int killed = pid > 0 && !nsk_kill(pid);
    ChannelDestroy(ch);
    return ok && killed;
}

int main(void)
{
    int note = (int)__nsk_arg[1];
    if (__nsk_arg[0]) target(note);
    if (note > 0) MsgSendPulse(note, 10, 1, 0);
    all = nsk_runmask(1);
    int pins = nsk_runmask(1u << 31) == -EINVAL && nsk_runmask(0) == 1 && parallel();
    pthread_attr_t a = { .__flags = NSK_THREAD_FPU };
    pthread_t t;
    void *v = 0;
    int fp = !pthread_create(&t, &a, migrate, 0) && !pthread_join(t, &v) && (long)v == 1;
    int stop = stop_resume_kill();
    printf("smptest: CPU mask 0x%x, pinned workers %s, FP/TLS migration %s, stop/resume/kill %s\n",
           arrived, pins ? "ok" : "FAIL", fp ? "ok" : "FAIL", stop ? "ok" : "FAIL");
    int ok = pins && fp && stop;
    if (note > 0) MsgSendPulse(note, 10, ok ? 2 : 3, 0);
    return !ok;
}
