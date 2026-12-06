/*
 * board: the Raspberry Pi 4's odds and ends as a small server, /dev/board.
 * It owns the GPIO block, the VideoCore mailbox and the watchdog, so that
 * unprivileged programs (the shell) can ask for what they may not do
 * themselves. Commands are lines of text, written to /dev/board:
 *
 *   led green on|off     the ACT LED (GPIO 42)
 *   led red on|off       the PWR LED (on the firmware's GPIO expander)
 *   clock <MHz>          run the cores at this frequency, e.g. 600 or 1500.
 *                        Left alone, the firmware drops them to 600 MHz
 *                        about a minute after boot.
 *   reboot               reset the board through the watchdog
 *   shutdown             the same, but the firmware then stops instead of
 *                        booting: safe to unplug (red LED on, green off)
 *
 * Reading /dev/random, which it also serves, gives random bytes from the
 * BCM2711's hardware generator (RNG200).
 *
 * Reading /dev/board gives one line about the board (revision, MAC
 * address, temperature, the SD controller's clock), from the firmware.
 *
 * Started by init with I/O privilege and the peripheral base address in
 * arg0, or with "start board" in the shell after a slay. (QNX splits this over several drivers and utilities: gpio-bcm2711,
 * the mbox client library, wdtkick.)
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <pthread.h>
#include <nsk.h>
#include "iomsg.h"

/* offsets from the peripheral base (0xFE000000 on the Pi 4) */
#define MBOX_OFF        0x00b000        /* page of the mailbox, which is at +0x880 */
#define PM_OFF          0x100000
#define GPIO_OFF        0x200000
#define RNG_OFF         0x104000

#define RNG_CTRL        (0x00 / 4)      /* bits 12:0: 1 = generate */
#define RNG_SOFT_RESET  (0x04 / 4)
#define RBG_SOFT_RESET  (0x08 / 4)
#define RNG_INT_STATUS  (0x18 / 4)
#define RNG_FIFO_DATA   (0x20 / 4)
#define RNG_FIFO_COUNT  (0x24 / 4)      /* low byte: words waiting */

#define MBOX_READ       (0x880 / 4)
#define MBOX_STATUS     (0x898 / 4)
#define MBOX_WRITE      (0x8a0 / 4)
#define MBOX_FULL       (1u << 31)
#define MBOX_EMPTY      (1u << 30)
#define MBOX_CH_PROP    8

#define TAG_GET_BOARD_REV   0x00010002
#define TAG_GET_MAC         0x00010003
#define TAG_GET_TEMP        0x00030006
#define TAG_GET_CLOCK_RATE  0x00030002
#define TAG_GET_CLOCK_MEASURED 0x00030047
#define TAG_GET_THROTTLED   0x00030046
#define TAG_SET_CLOCK_RATE  0x00038002
#define TAG_SET_REBOOT_FLAGS 0x00038064   /* bit 0: tryboot (undocumented; see Linux firmware: raspberrypi) */
#define CLOCK_ARM           3
#define CLOCK_EMMC2         12          /* the SD card controller's input clock */
#define TAG_SET_GPIO_STATE  0x00038041
#define TAG_GET_GPIO_CONFIG 0x00030043
#define TAG_SET_GPIO_CONFIG 0x00038043
#define EXP_GPIO_BASE       128         /* the firmware's numbers for the expander's pins */
#define EXP_PWR_LED_OFF     2           /* the line is called PWR_LED_OFF: 1 = red LED off */

#define GPFSEL4         (0x10 / 4)
#define GPSET1          (0x20 / 4)
#define GPCLR1          (0x2c / 4)
#define ACT_LED_GPIO    42

#define PM_RSTC         (0x1c / 4)
#define PM_RSTS         (0x20 / 4)
#define PM_WDOG         (0x24 / 4)
#define PM_RSTS_HALT    0x555u          /* "boot partition 63": the firmware halts */
#define PM_PASSWORD     0x5a000000u
#define PM_RSTC_FULL    0x20u

static volatile uint32_t *mbox, *pm, *gpio, *rng;
static uint32_t *prop;                  /* DMA memory for the property buffer */
static uint64_t prop_phys;

/* One property tag: `words` 32-bit values in, the same number back.
 * Returns 0 if the firmware answered the tag. */
static int property(uint32_t tag, uint32_t *val, unsigned words)
{
    unsigned n = 0;
    prop[n++] = (6 + words) * 4;        /* total size */
    prop[n++] = 0;                      /* request */
    prop[n++] = tag;
    prop[n++] = words * 4;              /* value buffer size */
    prop[n++] = 0;                      /* request */
    for (unsigned i = 0; i < words; i++)
        prop[n++] = val[i];
    prop[n] = 0;                        /* end tag */

    uint32_t addr = (uint32_t)prop_phys | 0xc0000000u | MBOX_CH_PROP;  /* VideoCore's view of RAM */
    for (int i = 0; mbox[MBOX_STATUS] & MBOX_FULL; i++) {
        if (i > 1000)
            return -1;
        usleep(1000);
    }
    mbox[MBOX_WRITE] = addr;
    for (int i = 0; ; i++) {
        while (mbox[MBOX_STATUS] & MBOX_EMPTY) {
            if (++i > 1000)
                return -1;
            usleep(1000);
        }
        if (mbox[MBOX_READ] == addr)
            break;
    }
    if (prop[1] != 0x80000000u)         /* the whole request; the firmware does not mark
                                           every tag as answered (the GPIO ones) */
        return -1;
    for (unsigned i = 0; i < words; i++)
        val[i] = prop[5 + i];
    return 0;
}

static int led_green(int on)
{
    unsigned shift = (ACT_LED_GPIO % 10) * 3;
    gpio[GPFSEL4] = (gpio[GPFSEL4] & ~(7u << shift)) | (1u << shift);  /* output */
    gpio[on ? GPSET1 : GPCLR1] = 1u << (ACT_LED_GPIO - 32);
    return 0;
}

/* The firmware drives this LED itself until the pin is made an ordinary
 * output; then it takes a state. (What Linux's gpio-raspberrypi-exp does.) */
static int led_red(int on)
{
    uint32_t pin = EXP_GPIO_BASE + EXP_PWR_LED_OFF, state = on ? 0 : 1;
    uint32_t get[5] = { pin, 0, 0, 0, 0 };          /* -> status, direction, polarity, pulls */
    if (property(TAG_GET_GPIO_CONFIG, get, 5))
        return -EIO;
    uint32_t set[6] = { pin, 1 /* output */, get[2] /* polarity as it is */, 0, 0, state };
    if (property(TAG_SET_GPIO_CONFIG, set, 6) || set[0] != 0)
        return -EIO;
    uint32_t v[2] = { pin, state };
    return property(TAG_SET_GPIO_STATE, v, 2) || v[0] != 0 ? -EIO : 0;
}

/* The sequence of Linux's bcm2835_wdt: say in RSTS whether the firmware is
 * to boot again or to halt, arm the watchdog, ask for a full reset. The
 * other bits of both registers are kept. */
static void reboot(int halt)
{
    uint32_t rsts = pm[PM_RSTS] & ~PM_RSTS_HALT;
    pm[PM_RSTS] = PM_PASSWORD | rsts | (halt ? PM_RSTS_HALT : 0);
    pm[PM_WDOG] = PM_PASSWORD | 10;     /* about 150 us */
    pm[PM_RSTC] = PM_PASSWORD | (pm[PM_RSTC] & ~0x30u) | PM_RSTC_FULL;
}

/* Reset and start the generator, as Linux's iproc-rng200 does. */
static void random_start(void)
{
    rng[RNG_CTRL] &= ~0x1fffu;
    rng[RNG_INT_STATUS] = 0xffffffff;
    rng[RBG_SOFT_RESET] |= 1;
    rng[RNG_SOFT_RESET] |= 1;
    rng[RNG_SOFT_RESET] &= ~1u;
    rng[RBG_SOFT_RESET] &= ~1u;
    rng[RNG_CTRL] = (rng[RNG_CTRL] & ~0x1fffu) | 1;
}

/* Up to n random bytes. After a reset the generator takes a while to warm
 * up, so the first bytes are waited for (with one restart on the way). If
 * none ever come (QEMU's model), later reads return at once with nothing. */
static unsigned random_bytes(uint8_t *out, unsigned n)
{
    static int state;                   /* 0: not yet delivered, 1: works, 2: given up */
    unsigned got = 0;
    int patience = state == 1 ? 200 : state == 0 ? 4000 : 0;
    if (!(rng[RNG_CTRL] & 1))
        random_start();
    for (int waited = 0; got < n; ) {
        if (!(rng[RNG_FIFO_COUNT] & 0xff)) {
            if (waited >= patience)
                break;
            if (state == 0 && waited == 1500)
                random_start();
            waited++;
            usleep(1000);
            continue;
        }
        uint32_t w = rng[RNG_FIFO_DATA];
        for (int i = 0; i < 4 && got < n; i++)
            out[got++] = (uint8_t)(w >> (8 * i));
        state = 1;
    }
    if (!got && state == 0)
        state = 2;
    return got;
}

/* Returns 0, or -errno for the client. */
static int command(char *line)
{
    char *end = line + strlen(line);
    while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' '))
        *--end = 0;
    if (!strncmp(line, "reboot", 6) || !strncmp(line, "shutdown", 8)) {
        /* "reboot", "reboot tryboot" or "reboot 0 tryboot" (and the same for
         * shutdown). tryboot: the firmware loads tryboot.txt instead of
         * config.txt once, on the next start; it clears the flag before it
         * starts what that file names, so a crash or reset after it brings
         * back config.txt. The flag is set first: if the firmware refuses, nothing reboots. */
        int halt = line[0] == 's';
        const char *rest = line + (halt ? 8 : 6);
        if (*rest && *rest != ' ')
            return -EINVAL;
        if (strstr(rest, "tryboot")) {
            uint32_t flags[1] = { 1 };
            if (property(TAG_SET_REBOOT_FLAGS, flags, 1))
                return -EIO;
        } else if (*rest && strcmp(rest, " 0")) {
            return -EINVAL;
        }
        reboot(halt);
        return 0;
    }
    if (!strncmp(line, "clock ", 6)) {
        long mhz = strtol(line + 6, 0, 10);
        uint32_t v[3] = { CLOCK_ARM, (uint32_t)mhz * 1000000u, 0 };    /* 0: turbo voltage allowed */
        if (mhz < 100 || mhz > 2200)
            return -EINVAL;
        return property(TAG_SET_CLOCK_RATE, v, 3) ? -EIO : 0;
    }
    if (!strncmp(line, "led ", 4)) {
        char *which = line + 4, *state = strchr(which, ' ');
        if (!state)
            return -EINVAL;
        *state++ = 0;
        int on = !strcmp(state, "on");
        if (!on && strcmp(state, "off"))
            return -EINVAL;
        if (!strcmp(which, "green"))
            return led_green(on);
        if (!strcmp(which, "red"))
            return led_red(on);
    }
    return -EINVAL;
}

static unsigned describe(char *out, size_t size)
{
    uint32_t rev[1] = { 0 }, mac[2] = { 0, 0 }, temp[2] = { 0, 0 }, clk[2] = { CLOCK_EMMC2, 0 };
    const uint8_t *m = (const uint8_t *)mac;
    property(TAG_GET_BOARD_REV, rev, 1);
    property(TAG_GET_MAC, mac, 2);
    property(TAG_GET_TEMP, temp, 2);
    property(TAG_GET_CLOCK_RATE, clk, 2);
    uint32_t arm[2] = { CLOCK_ARM, 0 }, armm[2] = { CLOCK_ARM, 0 }, thr[1] = { 0 };
    property(TAG_GET_CLOCK_RATE, arm, 2);           /* what the firmware runs the cores at */
    property(TAG_GET_CLOCK_MEASURED, armm, 2);
    property(TAG_GET_THROTTLED, thr, 1);
    return (unsigned)snprintf(out, size,
                              "revision %x, MAC %02x:%02x:%02x:%02x:%02x:%02x, %u.%u C, emmc2 %u Hz, "
                              "cores %u MHz (measured %u), throttled %x\n",
                              rev[0], m[0], m[1], m[2], m[3], m[4], m[5],
                              temp[1] / 1000, (temp[1] % 1000) / 100, clk[1], arm[1] / 1000000, armm[1] / 1000000,
                              thr[0]);
}

int main(void)
{
    uint64_t base = (uint64_t)__nsk_arg[0];

    mbox = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base + MBOX_OFF);
    pm = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base + PM_OFF);
    gpio = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base + GPIO_OFF);
    rng = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base + RNG_OFF);
    prop = nsk_dma_alloc(4096, &prop_phys);
    if (mbox == MAP_FAILED || pm == MAP_FAILED || gpio == MAP_FAILED || prop == MAP_FAILED)
        return 1;                               /* not privileged */

    int chid = ChannelCreate(0);
    if (chid < 0 || rng == MAP_FAILED || nsk_path_attach("/dev/board", chid) < 0 ||
        nsk_path_attach("/dev/random", chid) < 0)
        return 2;
    pthread_setname_np(0, "board");
    led_green(1);                               /* the system is up: green on, red off */
    int red = led_red(0);
    printf("board: /dev/board ready; green LED on, red LED %s\n",
           red ? "unchanged (the firmware did not answer)" : "off");

    static union {
        uint16_t         type;
        struct _io_write wr;
        struct _io_read  rd;
        struct _io_connect connect;
        char             raw[sizeof(struct _io_write) + IO_WRITE_MAX];
    } msg;
    static int told[64];                        /* per connection: its one line has been read */
    static int is_random[64];                   /* per connection: opened as /dev/random */

    for (;;) {
        struct _msg_info info;
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), &info);
        int *done = &told[(unsigned)info.coid % 64];

        if (rcvid <= 0) {
            continue;                           /* pulses: a client went away */
        } else if (msg.type == _IO_WRITE && msg.wr.nbytes < IO_WRITE_MAX) {
            char *text = msg.raw + sizeof(msg.wr);
            text[msg.wr.nbytes] = 0;
            int r = command(text);
            if (r)
                MsgError(rcvid, -r);
            else
                MsgReply(rcvid, msg.wr.nbytes, 0, 0);
        } else if (msg.type == _IO_READ && is_random[(unsigned)info.coid % 64]) {
            uint8_t bytes[256];
            unsigned n = random_bytes(bytes, msg.rd.nbytes < sizeof(bytes) ? msg.rd.nbytes : sizeof(bytes));
            MsgReply(rcvid, n, bytes, n);
        } else if (msg.type == _IO_READ) {
            char line[160];
            unsigned n = *done ? 0 : describe(line, sizeof(line));
            if (n > msg.rd.nbytes)
                n = msg.rd.nbytes;
            *done = 1;
            MsgReply(rcvid, n, line, n);        /* then 0: end of file */
        } else if (msg.type == _IO_CONNECT || msg.type == _IO_CLOSE) {
            msg.raw[sizeof(msg.raw) - 1] = 0;
            is_random[(unsigned)info.coid % 64] = msg.type == _IO_CONNECT &&
                !strcmp(msg.raw + sizeof(msg.connect), "/dev/random");
            *done = 0;
            MsgReply(rcvid, 0, 0, 0);
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }
}
