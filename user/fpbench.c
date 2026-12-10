/*
 * fpbench: what do threads that use floating point and SIMD cost?
 *
 * NSK gives a thread FP/SIMD state only when it first uses it, and saves
 * and restores that state (528 bytes) only when the processor goes from
 * one FP thread to a different FP thread. This program measures it:
 *
 *   1. a message round trip (MsgSend, MsgReceive, MsgReply: two thread
 *      switches) between two threads, where neither, one, or both use FP;
 *   2. the first FP instruction of a new thread (the trap that creates
 *      its state);
 *   3. plain throughput of scalar and SIMD (NEON) arithmetic.
 *
 * It is written against the kernel calls NSK shares with QNX Neutrino and
 * is meant to build unchanged for QNX (qcc -o fpbench fpbench.c), to
 * compare the two on the same board; that build has not been tried. This file is compiled without -mgeneral-regs-only.
 */
#ifdef __USAGE
%C - what floating point and SIMD cost: round trips, first-use trap, NEON

%C
#endif
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#ifdef __QNXNTO__
#include <sys/neutrino.h>
#include <time.h>
static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
#else
#include <nsk.h>
#include "neutrino.h"
static uint64_t now_ns(void) { return ClockTime(); }
#endif
#include <arm_neon.h>

#define ROUNDS  20000

static int chid, coid;
static volatile int server_fp;
static volatile double server_acc = 1.0;

static void *server(void *arg)
{
    char msg[8];
    (void)arg;
    for (;;) {
        int rcvid = MsgReceive(chid, msg, sizeof(msg), 0);
        if (rcvid <= 0)
            continue;
        if (server_fp)
            server_acc = server_acc * 1.0000001 + 0.5;      /* touches FP registers */
        MsgReply(rcvid, 0, msg, 1);
        if (msg[0] == 'q')
            return 0;
    }
}

static unsigned long round_trips(int client_fp, int srv_fp)
{
    volatile double acc = 1.0;
    char msg[8] = "x", reply[8];
    server_fp = srv_fp;
    for (int i = 0; i < 200; i++)                           /* warm up; FP states get created */
        MsgSend(coid, msg, 2, reply, sizeof(reply));
    uint64_t t0 = now_ns();
    for (int i = 0; i < ROUNDS; i++) {
        if (client_fp)
            acc = acc * 1.0000001 + 0.5;
        MsgSend(coid, msg, 2, reply, sizeof(reply));
    }
    return (unsigned long)((now_ns() - t0) / ROUNDS);
}

static volatile uint64_t first_fp_ns;

static void *first_use(void *arg)
{
    volatile double d = 3.0;
    uint64_t t0 = now_ns();
    d = d * 2.5;                                            /* this thread's first FP instruction */
    first_fp_ns = now_ns() - t0;
    (void)arg;
    return 0;
}

static float a[4096], b[4096], c[4096];

int main(void)
{
    pthread_t t;
    unsigned long base, one, both;

    chid = ChannelCreate(0);
    coid = ConnectAttach(0, 0, chid, 0, 0);
    pthread_create(&t, 0, server, 0);

    printf("fpbench: message round trips (2 thread switches each), ns:\n");
    base = round_trips(0, 0);
    printf("  neither thread uses FP        %5lu\n", base);
    one = round_trips(1, 0);
    printf("  the client uses FP            %5lu   (%s%ld)\n", one, one >= base ? "+" : "",
           (long)one - (long)base);
    both = round_trips(1, 1);
    printf("  both use FP                   %5lu   (%s%ld: state saved and restored twice)\n",
           both, both >= base ? "+" : "", (long)both - (long)base);
    base = round_trips(0, 0);
    printf("  neither, once more            %5lu\n", base);
    MsgSend(coid, "q", 2, &base, 1);
    pthread_join(t, 0);

    uint64_t worst = 0, sum = 0;
    for (int i = 0; i < 20; i++) {                          /* each new thread starts without FP state */
        pthread_create(&t, 0, first_use, 0);
        pthread_join(t, 0);
        sum += first_fp_ns;
        if (first_fp_ns > worst)
            worst = first_fp_ns;
    }
    printf("fpbench: first FP use in a new thread: %lu ns on average, %lu worst\n",
           (unsigned long)(sum / 20), (unsigned long)worst);

    /* y = a * x + y on 4096 floats, 2000 times: scalar, then four at a time with NEON */
    for (int i = 0; i < 4096; i++) {
        a[i] = (float)i * 0.5f;
        b[i] = 1.0f;
    }
    uint64_t t0 = now_ns();
    for (int r = 0; r < 2000; r++)
        for (int i = 0; i < 4096; i++) {
            volatile float v = 1.0001f * a[i] + b[i];       /* volatile: keep it scalar */
            c[i] = v;
        }
    uint64_t scalar = now_ns() - t0;
    t0 = now_ns();
    float32x4_t k = vdupq_n_f32(1.0001f);
    for (int r = 0; r < 2000; r++)
        for (int i = 0; i < 4096; i += 4)
            vst1q_f32(c + i, vmlaq_f32(vld1q_f32(b + i), vld1q_f32(a + i), k));
    uint64_t simd = now_ns() - t0;
    unsigned long n = 2000UL * 4096;
    printf("fpbench: a*x+y on %lu floats: scalar %lu ms (%lu M/s), NEON %lu ms (%lu M/s), check %d\n",
           n, (unsigned long)(scalar / 1000000), (unsigned long)(n * 1000 / (scalar + 1)),
           (unsigned long)(simd / 1000000), (unsigned long)(n * 1000 / (simd + 1)),
           (int)c[4095]);
    return 0;
}
