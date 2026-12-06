/*
 * SD card on a Synopsys DesignWare Mobile Storage controller (dw_mmc): the
 * RK3588's SDMMC, which the ROCK 5B's card slot is wired to (0xfe2c0000).
 * Written from the DesignWare databook's register list and the structure of
 * Linux's dw_mmc.c and U-Boot's dw_mmc.c.
 *
 * It takes over the controller the way U-Boot left it: U-Boot has just read
 * from the card (that is how it found the kernel), so the card is selected,
 * the bus is 4 bits wide and the clock is set. This driver does not touch
 * the clock tree (the SoC's clock controller) or the pins, and does not
 * start the card again. It does not know the card's size (that needs the
 * card's address, which only the initialisation sequence sees); sd_sectors()
 * is 0. Cards are taken to be block addressed (SDHC and SDXC).
 *
 * Polled, programmed I/O through the data FIFO, one command per transfer.
 * Read-only for now: sd_write() refuses.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>
#include "neutrino.h"
#include "sdhci.h"

#define R_CTRL      0x00
#define R_CLKENA    0x10
#define R_BLKSIZ    0x1c
#define R_BYTCNT    0x20
#define R_INTMASK   0x24
#define R_CMDARG    0x28
#define R_CMD       0x2c
#define R_RESP0     0x30
#define R_RINTSTS   0x44
#define R_STATUS    0x48
#define R_VERID     0x6c
#define R_HCON      0x70
#define R_BMOD      0x80

#define CTRL_FIFO_RESET (1u << 1)
#define CTRL_DMA_RESET  (1u << 2)
#define CTRL_USE_IDMAC  (1u << 25)

#define INT_CMD_DONE    (1u << 2)
#define INT_DATA_DONE   (1u << 3)
#define INT_ERRORS      ((1u << 1) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 10) | \
                         (1u << 11) | (1u << 12) | (1u << 13) | (1u << 15))
#define INT_CMD_ERRORS  ((1u << 1) | (1u << 6) | (1u << 8) | (1u << 12))   /* response error, CRC, timeout, locked */

#define ST_FIFO_COUNT(s) (((s) >> 17) & 0x1fff)
#define ST_DATA_BUSY    (1u << 9)

#define CMD_RESP        (1u << 6)
#define CMD_RESP_LONG   (1u << 7)
#define CMD_CRC         (1u << 8)
#define CMD_DATA        (1u << 9)
#define CMD_WRITE       (1u << 10)
#define CMD_AUTO_STOP   (1u << 12)
#define CMD_WAIT_PREV   (1u << 13)
#define CMD_STOP_ABORT  (1u << 14)
#define CMD_UPDATE_CLK  (1u << 21)
#define CMD_USE_HOLD    (1u << 29)
#define CMD_START       (1u << 31)

static volatile uint8_t *reg;
static unsigned data_off = 0x200;       /* where the FIFO is: 0x100 before version 2.40a */
static unsigned fifo_unit = 4;          /* bytes per FIFO entry: 2, 4 or 8 (HCON says) */
static uint32_t hold;                   /* CMD_USE_HOLD, if the controller needs it */

static inline uint32_t rd(unsigned off) { return *(volatile uint32_t *)(reg + off); }
static inline void wr(unsigned off, uint32_t v) { *(volatile uint32_t *)(reg + off) = v; }

static int wait_clear(unsigned off, uint32_t mask, unsigned ms)
{
    uint64_t end = ClockTime() + (uint64_t)ms * 1000000;
    while (rd(off) & mask)
        if (ClockTime() > end)
            return -1;
    return 0;
}

/* One command. Returns 0, or -1 (no answer or an error flag in RINTSTS). */
static int command(unsigned index, uint32_t arg, uint32_t flags, uint32_t *resp)
{
    if (wait_clear(R_CMD, CMD_START, 100))
        return -1;
    wr(R_RINTSTS, 0xffffffff);
    wr(R_CMDARG, arg);
    wr(R_CMD, CMD_START | hold | flags | index);
    uint64_t end = ClockTime() + 500000000ull;
    for (;;) {
        uint32_t st = rd(R_RINTSTS);
        if (st & INT_CMD_ERRORS)
            return -1;
        if (st & INT_CMD_DONE)
            break;
        if (ClockTime() > end)
            return -1;
    }
    if (resp)
        for (int i = 0; i < 4; i++)
            resp[i] = rd(R_RESP0 + 4u * (unsigned)i);
    return 0;
}

static void recover(void)
{
    wr(R_CTRL, rd(R_CTRL) | CTRL_FIFO_RESET);
    wait_clear(R_CTRL, CTRL_FIFO_RESET, 100);
    command(12, 0, CMD_RESP | CMD_CRC | CMD_STOP_ABORT, 0);    /* STOP_TRANSMISSION, in case */
    wait_clear(R_STATUS, ST_DATA_BUSY, 500);
    wr(R_RINTSTS, 0xffffffff);
}

/* Read `count` blocks from the FIFO into buf. */
static int read_data(uint8_t *buf, unsigned bytes)
{
    unsigned done = 0, unit = fifo_unit;
    uint64_t end = ClockTime() + 1000000000ull;
    while (done < bytes) {
        uint32_t st = rd(R_RINTSTS);
        unsigned n = ST_FIFO_COUNT(rd(R_STATUS));
        if (!n) {
            if ((st & INT_ERRORS) || ClockTime() > end)
                return -1;
            continue;
        }
        while (n-- && done < bytes) {
            if (unit == 8) {
                uint64_t w = *(volatile uint64_t *)(reg + data_off);
                memcpy(buf + done, &w, 8);
            } else if (unit == 2) {
                uint16_t w = *(volatile uint16_t *)(reg + data_off);
                memcpy(buf + done, &w, 2);
            } else {
                uint32_t w = rd(data_off);
                memcpy(buf + done, &w, 4);
            }
            done += unit;
        }
        end = ClockTime() + 1000000000ull;
    }
    end = ClockTime() + 500000000ull;
    for (;;) {                                      /* the controller's "data transfer over" */
        uint32_t st = rd(R_RINTSTS);
        if (st & INT_ERRORS)
            return -1;
        if (st & INT_DATA_DONE)
            return 0;
        if (ClockTime() > end)
            return -1;
    }
}

static int transfer(uint32_t sector, uint8_t *buf, unsigned count)
{
    if (wait_clear(R_STATUS, ST_DATA_BUSY, 500))
        recover();
    wr(R_BLKSIZ, 512);
    wr(R_BYTCNT, count * 512);
    uint32_t flags = CMD_RESP | CMD_CRC | CMD_DATA | CMD_WAIT_PREV | (count > 1 ? CMD_AUTO_STOP : 0);
    if (command(count > 1 ? 18 : 17, sector, flags, 0) || read_data(buf, count * 512)) {
        recover();
        return -1;
    }
    return 0;
}

int sd_read(uint32_t sector, uint8_t *buf, unsigned count)
{
    while (count) {
        unsigned n = count > 128 ? 128 : count;     /* 64 KiB per command */
        int tries = 3;
        while (transfer(sector, buf, n))
            if (!--tries)
                return -1;
        sector += n;
        buf += 512 * n;
        count -= n;
    }
    return 0;
}

int sd_write(uint32_t sector, const uint8_t *buf, unsigned count)
{
    (void)sector; (void)buf; (void)count;
    return -1;                                      /* not yet */
}

uint64_t sd_sectors(void)
{
    return 0;
}

/* Take over the controller. Returns 0, or a negative step number:
 * -1 no controller, -3 the card does not answer a read of sector 0. */
int sd_init(uint64_t reg_base, uint32_t clock_hz)
{
    (void)clock_hz;
    reg = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, reg_base);
    if (reg == MAP_FAILED)
        return -1;

    uint32_t ver = rd(R_VERID) & 0xffff;
    data_off = ver >= 0x240a ? 0x200 : 0x100;
    unsigned hw = (rd(R_HCON) >> 7) & 7;             /* 0: 16 bits, 1: 32, 2: 64 */
    fifo_unit = hw == 0 ? 2 : hw == 2 ? 8 : 4;
    wr(R_INTMASK, 0);                               /* polled */
    wr(R_BMOD, 1);                                  /* the internal DMA engine: reset it, then leave it off */
    wr(R_CTRL, (rd(R_CTRL) & ~CTRL_USE_IDMAC) | CTRL_FIFO_RESET | CTRL_DMA_RESET);
    wait_clear(R_CTRL, CTRL_FIFO_RESET | CTRL_DMA_RESET, 100);
    static uint8_t probe[512];
    int clk_on = rd(R_CLKENA) & 1;
    for (int k = 0; clk_on && k < 2; k++) {         /* with the hold register (Linux and U-Boot always do), then without */
        hold = k ? 0 : CMD_USE_HOLD;
        if (!transfer(0, probe, 1)) {
            printf("dwmmc: controller version %x, %u-bit FIFO, hold register %s\n", (unsigned)ver,
                   fifo_unit * 8, hold ? "on" : "off");
            return 0;
        }
    }
    /* what the controller was left with, for the person with the serial cable */
    printf("dwmmc: no answer. VERID %x HCON %x CLKENA %x CLKDIV %x CTYPE %x CTRL %x STATUS %x RINTSTS %x\n",
           (unsigned)ver, (unsigned)rd(R_HCON), (unsigned)rd(R_CLKENA), (unsigned)rd(0x08),
           (unsigned)rd(0x18), (unsigned)rd(R_CTRL), (unsigned)rd(R_STATUS), (unsigned)rd(R_RINTSTS));
    return -3;
}
