/*
 * SD card on a standard SD host controller (SDHCI): the Pi 4's EMMC2 and
 * the Pi 5's SDIO1, which the card slots are wired to. Written from the SD Host Controller
 * and SD Physical Layer simplified specifications.
 *
 * Deliberately the simplest thing that works: polled, programmed I/O (no
 * interrupts, no DMA), one block per command, one data line, 12.5 MHz. That
 * is a few hundred kilobytes a second, plenty for configuration files and
 * a new kernel image.
 */
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>
#include "neutrino.h"
#include "sdhci.h"

/* registers, as 32-bit words */
#define R_BLOCK         0x04            /* size 15:0, count 31:16 */
#define R_ARG           0x08
#define R_CMD           0x0c            /* transfer mode 15:0, command 31:16 */
#define R_RESP          0x10
#define R_DATA          0x20
#define R_STATE         0x24
#define R_CTRL0         0x28            /* host control, power, block gap, wake-up */
#define R_CTRL1         0x2c            /* clock, timeout, software reset */
#define R_INT           0x30
#define R_INT_EN        0x34
#define R_INT_SIG       0x38
#define R_CTRL2         0x3c            /* auto CMD12 errors 15:0, host control 2 31:16 */
#define R_CAPS          0x40

#define STATE_CMD_BUSY  (1u << 0)
#define STATE_DAT_BUSY  (1u << 1)

#define CTRL0_POWER_3V3 (0xfu << 8)     /* bus power on, 3.3 V */
#define CTRL1_CLK_INT   (1u << 0)
#define CTRL1_CLK_STABLE (1u << 1)
#define CTRL1_CLK_EN    (1u << 2)
#define CTRL1_TIMEOUT   (0xeu << 16)    /* the longest data timeout */
#define CTRL1_RESET_ALL (1u << 24)
#define CTRL1_RESET_CMD (1u << 25)
#define CTRL1_RESET_DAT (1u << 26)

#define CTRL2_1V8       (1u << 19)      /* host control 2 bit 3: 1.8 V signalling */

#define INT_CMD_DONE    (1u << 0)
#define INT_DATA_DONE   (1u << 1)
#define INT_WRITE_RDY   (1u << 4)
#define INT_READ_RDY    (1u << 5)
#define INT_ERROR       (1u << 15)

/* command register: index, then what to expect back */
#define RSP_NONE        0x00
#define RSP_136         0x09            /* R2: long, CRC checked */
#define RSP_48          0x1a            /* R1, R6, R7: CRC and index checked */
#define RSP_48_NOCRC    0x02            /* R3 */
#define RSP_48_BUSY     0x1b            /* R1b */
#define CMD_DATA        0x20
#define TM_READ         (1u << 4)

static volatile uint32_t *reg;
static uint32_t base_hz;
static int block_addressed;             /* SDHC/SDXC: sector numbers, not byte offsets */
static uint32_t rca;
static uint64_t sectors;

static inline uint32_t rd(uint32_t off) { return reg[off / 4]; }
static inline void wr(uint32_t off, uint32_t v) { reg[off / 4] = v; }

/* Wait until (register & mask) == want. Returns 0, or -1 after `ms`. */
static int wait_reg(uint32_t off, uint32_t mask, uint32_t want, unsigned ms)
{
    uint64_t end = ClockTime() + (uint64_t)ms * 1000000;
    while ((rd(off) & mask) != want)
        if (ClockTime() > end)
            return -1;
    return 0;
}

/* Wait for one of the interrupt status bits; an error bit ends the wait. */
static int wait_int(uint32_t bit, unsigned ms)
{
    uint64_t end = ClockTime() + (uint64_t)ms * 1000000;
    for (;;) {
        uint32_t st = rd(R_INT);
        if (st & INT_ERROR)
            return -1;
        if (st & bit) {
            wr(R_INT, bit);
            return 0;
        }
        if (ClockTime() > end)
            return -1;
    }
}

static void recover(void)
{
    wr(R_CTRL1, rd(R_CTRL1) | CTRL1_RESET_CMD | CTRL1_RESET_DAT);
    wait_reg(R_CTRL1, CTRL1_RESET_CMD | CTRL1_RESET_DAT, 0, 100);
    wr(R_INT, 0xffffffff);
}

static void set_clock(uint32_t hz)
{
    uint32_t div = (base_hz + 2 * hz - 1) / (2 * hz);       /* SD clock = base / (2 * div) */
    if (div > 0x3ff)
        div = 0x3ff;
    uint32_t c = rd(R_CTRL1) & ~0xffffu;
    wr(R_CTRL1, c);                                         /* clock off while it changes */
    c |= (div & 0xff) << 8 | ((div >> 8) & 3) << 6 | CTRL1_CLK_INT;
    wr(R_CTRL1, c);
    wait_reg(R_CTRL1, CTRL1_CLK_STABLE, CTRL1_CLK_STABLE, 100);
    wr(R_CTRL1, c | CTRL1_CLK_EN);
    usleep(2000);
}

/* Send a command without data. The response lands in resp[0..3]. */
static int command(unsigned index, uint32_t arg, uint32_t flags, uint32_t *resp)
{
    uint32_t busy = STATE_CMD_BUSY | (flags == RSP_48_BUSY ? STATE_DAT_BUSY : 0);
    if (wait_reg(R_STATE, busy, 0, 500))
        recover();
    wr(R_INT, 0xffffffff);
    wr(R_ARG, arg);
    wr(R_CMD, (uint32_t)index << 24 | flags << 16);
    if (wait_int(INT_CMD_DONE, 500) ||
        (flags == RSP_48_BUSY && wait_int(INT_DATA_DONE, 2000))) {
        recover();
        return -1;
    }
    if (resp)
        for (int i = 0; i < 4; i++)
            resp[i] = rd(R_RESP + 4 * (unsigned)i);
    return 0;
}

static int app_command(unsigned index, uint32_t arg, uint32_t flags, uint32_t *resp)
{
    if (command(55, rca << 16, RSP_48, 0))
        return -1;
    return command(index, arg, flags, resp);
}

/* One 512-byte block in or out. */
static int transfer(int write, uint32_t sector, uint8_t *buf)
{
    uint32_t word;
    if (wait_reg(R_STATE, STATE_CMD_BUSY | STATE_DAT_BUSY, 0, 1000))
        recover();
    wr(R_INT, 0xffffffff);
    wr(R_BLOCK, 1u << 16 | 512);
    wr(R_ARG, block_addressed ? sector : sector * 512);
    wr(R_CMD, (uint32_t)(write ? 24 : 17) << 24 | (RSP_48 | CMD_DATA) << 16 | (write ? 0 : TM_READ));
    if (wait_int(INT_CMD_DONE, 500) || wait_int(write ? INT_WRITE_RDY : INT_READ_RDY, 1000))
        goto fail;
    for (int i = 0; i < 512; i += 4) {
        if (write) {
            memcpy(&word, buf + i, 4);
            wr(R_DATA, word);
        } else {
            word = rd(R_DATA);
            memcpy(buf + i, &word, 4);
        }
    }
    if (wait_int(INT_DATA_DONE, 2000))                      /* for a write: the card has stored it */
        goto fail;
    return 0;
fail:
    recover();
    return -1;
}

int sd_read(uint32_t sector, uint8_t *buf, unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        int tries = 3;
        while (transfer(0, sector + i, buf + 512 * i))
            if (!--tries)
                return -1;
    }
    return 0;
}

int sd_write(uint32_t sector, const uint8_t *buf, unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        int tries = 3;
        while (transfer(1, sector + i, (uint8_t *)buf + 512 * i))
            if (!--tries)
                return -1;
    }
    return 0;
}

uint64_t sd_sectors(void)
{
    return sectors;
}

/* Bits [hi:lo] of the 128-bit CSD. The controller drops the CRC byte, so
 * the registers hold CSD bits 127:8 in resp[3..0] bits 119:0. */
static uint32_t csd_bits(const uint32_t *resp, unsigned hi, unsigned lo)
{
    uint64_t v = 0;
    for (unsigned b = hi + 1; b-- > lo; ) {
        unsigned p = b - 8;
        v = v << 1 | ((resp[p / 32] >> (p % 32)) & 1);
    }
    return (uint32_t)v;
}

/* Bring the controller and the card up. Returns 0, or a negative step
 * number for the message: -1 no controller, -3.. the command that failed
 * (-3: no answer at all, so most likely no card). `clock_hz` is the
 * controller's input clock if the caller knows it, or 0. */
int sd_init(uint64_t reg_base, uint32_t clock_hz)
{
    uint32_t resp[4];

    reg = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, reg_base);
    if (reg == MAP_FAILED)
        return -1;

    /* A card that the firmware switched to 1.8 V signalling (UHS-I, as a Pi 5
     * may boot) stays there until its power is cut, but the reset puts the
     * controller back to 3.3 V: keep the setting, and the card answers. The
     * pads' own supply is a regulator outside the controller, left as the
     * firmware set it. */
    uint32_t v18 = rd(R_CTRL2) & CTRL2_1V8;
    wr(R_CTRL1, rd(R_CTRL1) | CTRL1_RESET_ALL);
    if (wait_reg(R_CTRL1, CTRL1_RESET_ALL, 0, 500))
        return -1;
    base_hz = clock_hz ? clock_hz : ((rd(R_CAPS) >> 8) & 0xff) * 1000000;
    if (!base_hz)
        base_hz = 100000000;                                /* the Pi 4 firmware's default */
    wr(R_CTRL0, CTRL0_POWER_3V3);                           /* one data line, 3.3 V */
    if (v18)
        wr(R_CTRL2, rd(R_CTRL2) | v18);
    wr(R_INT_SIG, 0);                                       /* polled: no interrupt line */
    wr(R_INT_EN, 0xffffffff);
    wr(R_CTRL1, (rd(R_CTRL1) & ~(0xfu << 16)) | CTRL1_TIMEOUT);
    set_clock(400000);
    usleep(10000);
    /* No look at the card-detect bit: on the Pi 4 it is not wired to the
     * controller. A missing card shows as no answer to the commands below. */

    rca = 0;
    command(0, 0, RSP_NONE, 0);                             /* GO_IDLE_STATE */
    usleep(2000);
    int v2 = !command(8, 0x1aa, RSP_48, resp) && (resp[0] & 0xfff) == 0x1aa;
    for (int i = 0; ; i++) {                                /* until the card has powered up */
        if (app_command(41, 0x00ff8000 | (v2 ? 1u << 30 : 0), RSP_48_NOCRC, resp))
            return -3;
        if (resp[0] & (1u << 31))
            break;
        if (i > 200)
            return -4;
        usleep(10000);
    }
    block_addressed = (resp[0] >> 30) & 1;
    if (command(2, 0, RSP_136, 0))                          /* ALL_SEND_CID */
        return -5;
    if (command(3, 0, RSP_48, resp))                        /* the card picks its address */
        return -6;
    rca = resp[0] >> 16;
    if (command(9, rca << 16, RSP_136, resp))               /* SEND_CSD: the size */
        return -7;
    if (csd_bits(resp, 127, 126) == 1) {                    /* CSD version 2: SDHC, SDXC */
        sectors = ((uint64_t)csd_bits(resp, 69, 48) + 1) * 1024;
    } else {
        uint32_t c_size = csd_bits(resp, 73, 62), mult = csd_bits(resp, 49, 47);
        uint32_t bl_len = csd_bits(resp, 83, 80);
        sectors = ((uint64_t)(c_size + 1) << (mult + 2) << bl_len) / 512;
    }
    if (command(7, rca << 16, RSP_48_BUSY, 0))              /* select it */
        return -8;
    set_clock(12500000);                                    /* half of what any card can do */
    if (!block_addressed && command(16, 512, RSP_48, 0))
        return -9;
    return 0;
}
