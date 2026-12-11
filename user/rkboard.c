/*
 * rkboard: the board server of the ROCK 5B (RK3588): /dev/board, as "board"
 * is on the Raspberry Pi. It answers "cat /dev/board" with one line (the
 * shell's "clock" prints from it), and takes "reboot" and "shutdown".
 *
 * NSK runs on the four Cortex-A55. Their cluster has a PLL, LPLL, and so
 * have the two pairs of Cortex-A76 (B0PLL, B1PLL). Radxa's U-Boot leaves
 * all three switched off and the A55 on the cluster's other source, a ring
 * oscillator on the chip ("PVTPLL") whose speed follows the supply voltage:
 * measured here, about 1.2 GHz at the 0.75 V the regulator starts with.
 * That is also the most Linux's table of operating points allows at that
 * voltage (1200 MHz at 0.7125 V; 1416 MHz needs 0.7625 V, 1800 MHz 0.95 V).
 *
 * So "clock <MHz>" is refused: faster needs a higher voltage first, from
 * the RK806 regulator on SPI, for which NSK has no driver, and slower gains
 * nothing. The allowed range is therefore the one measured frequency.
 *
 * Registers after Linux: drivers/clk/rockchip/clk-pll.c and clk-rk3588.c.
 */
#ifdef __USAGE
%C - ROCK 5B: the board server, /dev/board

runio %C        (init does this)

cat /dev/board shows the board, the measured clock of the cores and the
range "clock <MHz>" may set (none on this board). Written to /dev/board:
  reboot   shutdown
#endif
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>
#include "iomsg.h"

#define DSU_CRU         0xfd818000UL    /* the A55 cluster: LPLL */
#define BIG0_CRU        0xfd810000UL    /* A76 cores 4 and 5: B0PLL */
#define BIG1_CRU        0xfd812000UL    /* A76 cores 6 and 7: B1PLL */
#define LITCORE_GRF     0xfd598000UL    /* settings of the A55 cluster, its ring oscillator among them */
#define LPLL_CON        (0x40 / 4)      /* its PLL_CON(16) */
#define BPLL_CON        0
#define MODE_CON        (0x280 / 4)     /* bits 1:0: 0 the 24 MHz crystal, 1 the PLL */
#define CLKSEL(n)       ((0x300 + 4 * (n)) / 4)

#define CON1_PWRDOWN    (1u << 13)
#define CON6_LOCK       (1u << 15)

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

/* 64 additions, each needing the result of the one before, so one a cycle
 * whatever the core can do at once; then the loop's subtraction and branch,
 * which add one or two cycles depending on where the code lies (a loop of
 * only those two measured 618 or 1236 MHz for that reason). Taken as 65. */
static unsigned measure_mhz(void)
{
    uint64_t loops = 400000, n = loops, x = 0, t0 = now_us();
    __asm__ volatile("1: .rept 64; add %1, %1, #1; .endr; subs %0, %0, #1; b.ne 1b" : "+r"(n), "+r"(x) :: "cc");
    uint64_t us = now_us() - t0;
    return us ? (unsigned)(loops * 65 / us) : 0;
}

static unsigned pll_mhz(volatile uint32_t *con)
{
    uint32_t m = con[0] & 0x3ff, p = con[1] & 0x3f, s = (con[1] >> 6) & 7, k = con[2] & 0xffff;
    if (!p)
        return 0;
    return (unsigned)(((uint64_t)24 * (m * 65536ull + k) / 65536 / p) >> s);
}

static void show(const char *name, volatile uint32_t *cru, unsigned con)
{
    printf("board: %-5s %4u MHz (m %u, p %u, s %u)%s%s; mode %x; clock selects %04x %04x\n", name,
           pll_mhz(&cru[con]), cru[con] & 0x3ff, cru[con + 1] & 0x3f, (cru[con + 1] >> 6) & 7,
           cru[con + 6] & CON6_LOCK ? "" : ", NOT LOCKED", cru[con + 1] & CON1_PWRDOWN ? ", powered down" : "",
           cru[MODE_CON] & 0xffff, cru[CLKSEL(0)] & 0xffff, cru[CLKSEL(1)] & 0xffff);
}

static volatile uint32_t *dsu;

/* The status line. "cores N MHz (measured N)" and "clock range" are what
 * the shell's "clock" and "temp" look for. */
static unsigned describe(char *out, size_t size)
{
    unsigned mhz = measure_mhz();
    int lpll = (dsu[MODE_CON] & 3) == 1 && !(dsu[LPLL_CON + 1] & CON1_PWRDOWN);
    return (unsigned)snprintf(out, size,
                              "radxa-rock5b, cores %u MHz (measured %u), clock range %u-%u MHz "
                              "(fixed: %s; faster needs a higher core voltage)\n",
                              mhz, mhz, mhz, mhz, lpll ? "LPLL" : "the ring oscillator, LPLL is off");
}

static int command(const char *line)
{
    if (!strncmp(line, "reboot", 6) || !strncmp(line, "shutdown", 8)) {
        int r = nsk_power(line[0] == 's');      /* through the firmware (PSCI); returns only if it cannot */
        return r < 0 ? r : -EIO;
    }
    if (!strncmp(line, "clock ", 6))
        return -EOPNOTSUPP;
    return -EINVAL;
}

int main(void)
{
    dsu = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, DSU_CRU);
    volatile uint32_t *big0 = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, BIG0_CRU);
    volatile uint32_t *big1 = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, BIG1_CRU);
    volatile uint32_t *grf = mmap_device_memory(0, 0x1000, PROT_READ | PROT_NOCACHE, 0, LITCORE_GRF);
    if ((void *)dsu == MAP_FAILED || (void *)big0 == MAP_FAILED || (void *)big1 == MAP_FAILED) {
        printf("board: cannot map the clock registers (start it with runio)\n");
        return 1;
    }
    int chid = ChannelCreate(0);
    if (chid < 0 || nsk_path_attach("/dev/board", chid) < 0)
        return 2;
    pthread_setname_np(0, "board");
    show("LPLL", dsu, LPLL_CON);
    printf("board: A55 clock selects %04x %04x %04x; ring oscillator setup %08x %08x\n", dsu[CLKSEL(5)] & 0xffff,
           dsu[CLKSEL(6)] & 0xffff, dsu[CLKSEL(7)] & 0xffff, grf == MAP_FAILED ? 0 : grf[0x40 / 4],
           grf == MAP_FAILED ? 0 : grf[0x44 / 4]);
    show("B0PLL", big0, BPLL_CON);
    show("B1PLL", big1, BPLL_CON);
    printf("board: /dev/board ready (ROCK 5B); the cores run at about %u MHz\n", measure_mhz());

    static union {
        uint16_t         type;
        struct _io_write wr;
        struct _io_read  rd;
        char             raw[sizeof(struct _io_write) + IO_WRITE_MAX];
    } msg;
    static int told[64];                        /* per connection: its one line has been read */

    for (;;) {
        struct _msg_info info;
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), &info);
        int *done = &told[(unsigned)info.coid % 64];

        if (rcvid <= 0) {
            continue;
        } else if (msg.type == _IO_WRITE && msg.wr.nbytes < IO_WRITE_MAX) {
            char *text = msg.raw + sizeof(msg.wr);
            text[msg.wr.nbytes] = 0;
            int r = command(text);
            if (r)
                MsgError(rcvid, -r);
            else
                MsgReply(rcvid, msg.wr.nbytes, 0, 0);
        } else if (msg.type == _IO_READ) {
            char line[256];
            unsigned n = *done ? 0 : describe(line, sizeof(line));
            if (n > msg.rd.nbytes)
                n = msg.rd.nbytes;
            *done = 1;
            MsgReply(rcvid, n, line, n);        /* then 0: end of file */
        } else if (msg.type == _IO_CONNECT || msg.type == _IO_CLOSE) {
            *done = 0;
            MsgReply(rcvid, 0, 0, 0);
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }
}
