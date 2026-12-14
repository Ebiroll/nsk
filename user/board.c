/*
 * board: the Raspberry Pi 4's and Pi 5's odds and ends as a small server,
 * /dev/board. It owns the VideoCore mailbox, the watchdog, the GPIO block
 * (Pi 4) and the fan (Pi 5), so that unprivileged programs (the shell) can
 * ask for what they may not do themselves. Commands are lines of text,
 * written to /dev/board:
 *
 *   led green on|off     the ACT LED (GPIO 42)                     Pi 4
 *   led red on|off       the PWR LED (on the firmware's GPIO expander)  Pi 4
 *   clock <MHz>          run the cores at this frequency, e.g. 600 or 1500.
 *                        Left alone, the Pi 4's firmware drops them to
 *                        600 MHz about a minute after boot.
 *   fan <0-255>|auto     the fan on the Pi 5's fan connector: a fixed speed
 *                        (0 off, 255 full), or by temperature (the default:
 *                        Linux's steps, 30% from 50 C ... full from 75 C) Pi 5
 *   reboot [tryboot]     reset the board through the watchdog
 *   shutdown [tryboot]   the same, but the firmware then stops instead of
 *                        booting: safe to unplug (Pi 4: red LED on, green off)
 *
 * Reading /dev/random, which it also serves, gives random bytes from the
 * hardware generator (RNG200).
 *
 * Reading /dev/board gives one line about the board (revision, MAC
 * address, temperature, the SD controller's clock, the cores' clock, the
 * fan), from the firmware.
 *
 * Started by init with I/O privilege. arg0: the Pi 4's peripheral base
 * (0xfe000000), or the Pi 5's SoC base (0x10_7c00_0000), and then arg1 is
 * where RP1 is (for the fan; 0: no fan). Or with "start board" in the shell
 * after a slay (Pi 4). The Pi 5's mailbox, watchdog and generator are at
 * other offsets, and its firmware takes plain physical addresses in the
 * mailbox (QNX's mbox utility for the BCM2712 does the same); the fan is
 * PWM1 channel 3 in RP1, set up as the QNX BSP's fan driver does. (QNX
 * splits this over several drivers and utilities: gpio-bcm2711, the mbox
 * client library, wdtkick, fan.)
 */
#ifdef __USAGE
%C - the Raspberry Pi 4/5 board server, /dev/board (started by init)

runio %C <SoC peripheral base> [<RP1 base> (Pi 5)]
Commands, written to /dev/board (the shell's led, clock, fan, reboot,
shutdown and temp use them):
  led green|red on|off   clock <MHz>   fan <0-255>|auto   reboot [tryboot]
  shutdown [tryboot]
Reading /dev/board gives a status line; /dev/random gives random bytes.
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <pthread.h>
#include <time.h>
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
#define TAG_NOTIFY_XHCI_RESET 0x00030058  /* Pi 4: load the VL805 USB controller's firmware again; value: its PCI
                                            address, bus << 20 | device << 15 | function << 12 */
#define TAG_SET_REBOOT_FLAGS 0x00038064   /* bit 0: tryboot (undocumented; see Linux firmware: raspberrypi) */
#define CLOCK_ARM           3
#define CLOCK_EMMC2         12          /* the SD card controller's input clock */
#define TAG_GET_RTC_REG     0x00030087   /* Pi 5: the clock in the power chip; values: register, contents */
#define TAG_SET_RTC_REG     0x00038087
#define RTC_REG_TIME        0            /* seconds since 1970 */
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

/* the Pi 5: offsets from the SoC base, 0x10_7c00_0000 */
#define PI5_SOC_BASE    0x107c000000UL
#define PI5_MBOX_OFF    0x0013000       /* mailbox at +0x880 in that page, as on the Pi 4 */
#define PI5_PM_OFF      0x1200000
#define PI5_RNG_OFF     0x1208000

/* the Pi 5's fan: RP1's PWM1, channel 3 (offsets from RP1's base) */
#define RP1_CLOCKS      0x018000
#define RP1_CLK_PWM1_CTRL (0x84 / 4)
#define RP1_PWM1        0x09c000
#define RP1_IO_BANK2    0x0d8000        /* GPIO 34..53 */
#define RP1_PADS_BANK2  0x0f8000
#define FAN_GPIO_OFF    11              /* GPIO45 is bank 2's 11th */
#define GPIO_CTRL(o)    (((o) * 2 + 1))  /* word index of a pin's CTRL */
#define GPIO_FUNCSEL    0x1fu           /* alt0 on GPIO45 is PWM1_CHAN3 */
#define PAD(o)          (1 + (o))       /* word index of a pin's pad */
#define PAD_OD          (1u << 7)       /* output disabled */
#define PAD_IE          (1u << 6)
#define PAD_PUE         (1u << 3)
#define PAD_PDE         (1u << 2)
#define PWM_GLOBAL      (0x00 / 4)
#define PWM_CH3_CTRL    (0x44 / 4)
#define PWM_CH3_RANGE   (0x48 / 4)
#define PWM_CH3_PHASE   (0x4c / 4)
#define PWM_CH3_DUTY    (0x50 / 4)
#define PWM_UPDATE      (1u << 31)      /* take the new range and duty */
#define PWM_CH3_ENABLE  (1u << 3)
#define PWM_CH3_MODE    (1u | 1u << 3 | 1u << 8)  /* trailing-edge mark-space, inverted, FIFO pop */
#define PWM_PERIOD_NS   41566           /* about 24 kHz, from a 50 MHz clock (20 ns) */

static int pi5;
#define CLOCK_MAX_MHZ   (pi5 ? 3000 : 2200)     /* what "clock <MHz>" takes, from 100 */
static uint64_t rp1_at;                /* RP1's registers (Pi 5), for the status line: the shell's start */
static volatile uint32_t *mbox, *pm, *gpio, *rng, *pwm;
static uint32_t *prop;                  /* DMA memory for the property buffer */
static uint64_t prop_phys;
static pthread_mutex_t prop_lock = PTHREAD_MUTEX_INITIALIZER;   /* the fan thread asks too */
static uint32_t fan_range;
static int fan_auto = 1, fan_level = -1;

static int property_locked(uint32_t tag, uint32_t *val, unsigned words);
static int mbox_call(void);

/* One property tag: `words` 32-bit values in, the same number back.
 * Returns 0 if the firmware answered the tag. */
static int property(uint32_t tag, uint32_t *val, unsigned words)
{
    pthread_mutex_lock(&prop_lock);
    int r = property_locked(tag, val, words);
    pthread_mutex_unlock(&prop_lock);
    return r;
}

static int property_locked(uint32_t tag, uint32_t *val, unsigned words)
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

    if (mbox_call())
        return -1;
    for (unsigned i = 0; i < words; i++)
        val[i] = prop[5 + i];
    return 0;
}

/* Hand the request in `prop` to the firmware and wait for its answer. */
static int mbox_call(void)
{
    /* the Pi 4's VideoCore sees RAM at 0xc0000000; the Pi 5's firmware takes
       the physical address */
    uint32_t addr = (uint32_t)prop_phys | (pi5 ? 0 : 0xc0000000u) | MBOX_CH_PROP;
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
    return 0;
}

/* ---- the screen ----------------------------------------------------------
 * The firmware's framebuffer on the HDMI output: asked for once, in one
 * request with all its tags as the firmware wants it, and then described in
 * the status line for nsk_fbdraw, the process that draws into it. */
static struct { uint32_t addr, size, pitch, width, height; } fb;

static int fb_allocate(unsigned width, unsigned height, unsigned bits)
{
    unsigned n = 2, at_size, at_pitch, at_alloc;

    if (fb.addr)
        return 0;                               /* once: the firmware gives no second one */
    pthread_mutex_lock(&prop_lock);
    prop[n++] = 0x00048003; prop[n++] = 8; prop[n++] = 0; prop[n++] = width; prop[n++] = height;   /* physical size */
    at_size = n;
    prop[n++] = 0x00048004; prop[n++] = 8; prop[n++] = 0; prop[n++] = width; prop[n++] = height;   /* virtual size */
    prop[n++] = 0x00048009; prop[n++] = 8; prop[n++] = 0; prop[n++] = 0; prop[n++] = 0;            /* offset */
    prop[n++] = 0x00048005; prop[n++] = 4; prop[n++] = 0; prop[n++] = bits;                         /* depth */
    prop[n++] = 0x00048006; prop[n++] = 4; prop[n++] = 4; prop[n++] = 1;                           /* RGB */
    at_pitch = n;
    prop[n++] = 0x00040008; prop[n++] = 4; prop[n++] = 4; prop[n++] = 0;                           /* pitch? */
    at_alloc = n;
    prop[n++] = 0x00040001; prop[n++] = 8; prop[n++] = 0; prop[n++] = 16; prop[n++] = 0;           /* allocate */
    prop[n++] = 0;
    while (n & 3)
        prop[n++] = 0;
    prop[0] = n * 4;
    prop[1] = 0;
    int r = mbox_call();
    if (!r && prop[at_alloc + 3] && prop[at_alloc + 4]) {
        fb.addr = prop[at_alloc + 3] & 0x3fffffffu;     /* the VideoCore's address of it: ours without the top bits */
        fb.size = prop[at_alloc + 4];
        fb.pitch = prop[at_pitch + 3];
        fb.width = prop[at_size + 3];
        fb.height = prop[at_size + 4];
    } else {
        uint32_t displays[1] = { 0 };
        int d = property_locked(0x00040013, displays, 1);       /* how many displays the firmware has found */
        if (d)
            printf("board: the firmware gives no framebuffer\n");
        else
            printf("board: the firmware gives no framebuffer: it has found %u screen%s (HDMI must be connected "
                   "when the board starts)\n", displays[0], displays[0] == 1 ? "" : "s");
        r = -1;
    }
    pthread_mutex_unlock(&prop_lock);
    return r ? -EIO : 0;
}

/* ---- the Pi 5's fan ------------------------------------------------------ */

static void fan_set(int level)
{
    if (!pwm)
        return;
    pwm[PWM_CH3_DUTY] = (uint32_t)level * fan_range / 255;
    pwm[PWM_GLOBAL] = pwm[PWM_GLOBAL] | PWM_UPDATE;
    fan_level = level;
}

/* RP1's PWM1 clock on, and channel 3 as the QNX BSP's fan driver sets it */
static int fan_init(uint64_t rp1)
{
    volatile uint32_t *clk = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, rp1 + RP1_CLOCKS);
    volatile uint32_t *p = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, rp1 + RP1_PWM1);
    volatile uint32_t *io = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, rp1 + RP1_IO_BANK2);
    volatile uint32_t *pads = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, rp1 + RP1_PADS_BANK2);
    if (clk == MAP_FAILED || p == MAP_FAILED || io == MAP_FAILED || pads == MAP_FAILED)
        return -1;
    /* The fan's pin to PWM1 channel 3 with a pull-down, as QNX's
       "gpio-rp1 set 45 a0 pd": without it the PWM drives nothing */
    uint32_t ctrl = io[GPIO_CTRL(FAN_GPIO_OFF)], pad = pads[PAD(FAN_GPIO_OFF)];
    io[GPIO_CTRL(FAN_GPIO_OFF)] = ctrl & ~GPIO_FUNCSEL;
    pads[PAD(FAN_GPIO_OFF)] = (pad & ~(PAD_OD | PAD_PUE)) | PAD_IE | PAD_PDE;
    printf("board: fan pin GPIO45 ctrl %x -> %x, pad %x -> %x\n", (unsigned)ctrl,
           (unsigned)io[GPIO_CTRL(FAN_GPIO_OFF)], (unsigned)pad, (unsigned)pads[PAD(FAN_GPIO_OFF)]);
    clk[RP1_CLK_PWM1_CTRL] = 0x11000840;        /* enabled, its source: as QNX's fan driver */
    pwm = p;
    fan_range = PWM_PERIOD_NS / 20;
    pwm[PWM_CH3_RANGE] = fan_range;
    pwm[PWM_CH3_PHASE] = 0;
    pwm[PWM_CH3_DUTY] = 0;
    pwm[PWM_CH3_CTRL] = PWM_CH3_MODE;
    pwm[PWM_GLOBAL] = PWM_UPDATE | PWM_CH3_ENABLE;
    return 0;
}

/* Linux's steps for the Pi 5 (bcm2712-rpi-5-b.dts: cooling levels 0 75
   125 175 250 at 50, 60, 67.5 and 75 C), each left 5 C below where it was
   taken, so that the fan does not hunt */
static void fan_follow(int millic)
{
    static const int trip[] = { 50000, 60000, 67500, 75000 }, level[] = { 0, 75, 125, 175, 250 };
    static int step;
    while (step < 4 && millic >= trip[step])
        step++;
    while (step > 0 && millic < trip[step - 1] - 5000)
        step--;
    if (level[step] != fan_level)
        fan_set(level[step]);
}

static void *fan_thread(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t t[2] = { 0, 0 };
        if (fan_auto && property(TAG_GET_TEMP, t, 2) == 0)
            fan_follow((int)t[1]);
        sleep(2);
    }
    return 0;
}

static int led_green(int on)
{
    if (!gpio)
        return -ENOSYS;                 /* Pi 5: its LEDs are not ours yet */
    unsigned shift = (ACT_LED_GPIO % 10) * 3;
    gpio[GPFSEL4] = (gpio[GPFSEL4] & ~(7u << shift)) | (1u << shift);  /* output */
    gpio[on ? GPSET1 : GPCLR1] = 1u << (ACT_LED_GPIO - 32);
    return 0;
}

/* The firmware drives this LED itself until the pin is made an ordinary
 * output; then it takes a state. (What Linux's gpio-raspberrypi-exp does.) */
static int led_red(int on)
{
    if (pi5)
        return -ENOSYS;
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

/* The Pi 5's own clock: in its power management chip, reached through the
 * firmware. It runs while the board has power, plugged in or from a battery
 * on the J5 connector; without either it starts again from nothing, which
 * shows as a year before 2025.
 * rtc_to_system(): 0 if the system time was set from it, -ENODEV if the
 * clock holds no time, -EIO if the firmware does not know the tag. */
static int rtc_to_system(void)
{
    uint32_t v[2] = { RTC_REG_TIME, 0 };
    struct timespec ts = { 0, 0 };

    if (!pi5 || property(TAG_GET_RTC_REG, v, 2))
        return -EIO;
    if (v[1] < 1735689600u)                     /* 2025-01-01 */
        return -ENODEV;
    ts.tv_sec = (time_t)v[1];
    return clock_settime(CLOCK_REALTIME, &ts) ? -errno : 0;
}

static int system_to_rtc(void)
{
    uint32_t v[2] = { RTC_REG_TIME, (uint32_t)time(0) };

    if (!pi5)
        return -ENOSYS;
    if (v[1] < 1735689600u)
        return -EINVAL;                         /* the system time is not set */
    return property(TAG_SET_RTC_REG, v, 2) ? -EIO : 0;
}

/* Returns 0, or -errno for the client. */
static int command(char *line)
{
    char *eol = line + strlen(line);
    while (eol > line && (eol[-1] == '\n' || eol[-1] == '\r' || eol[-1] == ' '))
        *--eol = 0;
    if (!strncmp(line, "fb", 2) && (!line[2] || line[2] == ' ')) {      /* "fb [<width> <height> [<bits>]]" */
        char *rest = line + 2;
        unsigned long w = strtoul(rest, &rest, 10), h = strtoul(rest, &rest, 10), bits = strtoul(rest, &rest, 10);
        return fb_allocate(w ? (unsigned)w : 1920, h ? (unsigned)h : 1080, bits == 16 ? 16 : 32);
    }
    if (!strcmp(line, "xhci-reset")) {          /* Pi 4, after a PCIe reset: the firmware gives the VL805 its code again */
        uint32_t v[1] = { 1u << 20 };           /* bus 1, device 0, function 0 */
        if (pi5)
            return -ENOSYS;
        return property(TAG_NOTIFY_XHCI_RESET, v, 1) ? -EIO : 0;
    }
    if (!strcmp(line, "rtc"))                   /* system time from the board's clock */
        return pi5 ? rtc_to_system() : -ENOSYS;
    if (!strcmp(line, "rtc set"))               /* the board's clock from the system time */
        return system_to_rtc();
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
        if (mhz < 100 || mhz > CLOCK_MAX_MHZ)
            return -EINVAL;
        if (property(TAG_SET_CLOCK_RATE, v, 3))
            return -EIO;
        /* The firmware answers with the rate it set; with force_turbo=1 in
           config.txt it keeps the cores at their maximum whatever we ask */
        uint32_t now[2] = { CLOCK_ARM, 0 };
        property(TAG_GET_CLOCK_RATE, now, 2);
        if (now[1] / 1000000u != (uint32_t)mhz) {
            printf("board: asked for %ld MHz, cores at %u MHz (force_turbo=1 in config.txt?)\n",
                   mhz, now[1] / 1000000u);
            return -EPERM;
        }
        return 0;
    }
    if (!strncmp(line, "fan ", 4)) {
        const char *arg = line + 4;
        if (!pwm)
            return -ENOSYS;
        if (!strcmp(arg, "auto")) {
            fan_auto = 1;
            uint32_t t[2] = { 0, 0 };
            if (property(TAG_GET_TEMP, t, 2) == 0)
                fan_follow((int)t[1]);
            return 0;
        }
        char *end;
        long level = !strcmp(arg, "off") ? 0 : !strcmp(arg, "on") ? 255 : strtol(arg, &end, 10);
        if (level < 0 || level > 255 || (strcmp(arg, "off") && strcmp(arg, "on") && (end == arg || *end)))
            return -EINVAL;
        fan_auto = 0;
        fan_set((int)level);
        return 0;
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
    char fan[128] = "";
    if (pwm)
        snprintf(fan, sizeof(fan), ", fan %s%d/255", fan_auto ? "auto " : "", fan_level < 0 ? 0 : fan_level);
    if (rp1_at)
        snprintf(fan + strlen(fan), sizeof(fan) - strlen(fan), ", rp1 %lx", (unsigned long)rp1_at);
    if (fb.addr)
        snprintf(fan + strlen(fan), sizeof(fan) - strlen(fan), ", fb %x %u %u %u %u", fb.addr, fb.size,
                 fb.pitch, fb.width, fb.height);
    return (unsigned)snprintf(out, size,
                              "%srevision %x, MAC %02x:%02x:%02x:%02x:%02x:%02x, %u.%u C, emmc2 %u Hz, "
                              "cores %u MHz (measured %u), throttled %x%s, clock range 100-%u MHz\n",
                              pi5 ? "raspberrypi5, " : "", rev[0], m[0], m[1], m[2], m[3], m[4], m[5],
                              temp[1] / 1000, (temp[1] % 1000) / 100, clk[1], arm[1] / 1000000, armm[1] / 1000000,
                              thr[0], fan, CLOCK_MAX_MHZ);
}

int main(void)
{
    uint64_t base = (uint64_t)__nsk_arg[0], rp1 = (uint64_t)__nsk_arg[1];
    pi5 = base == PI5_SOC_BASE;
    rp1_at = pi5 ? rp1 : 0;

    mbox = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base + (pi5 ? PI5_MBOX_OFF : MBOX_OFF));
    pm = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base + (pi5 ? PI5_PM_OFF : PM_OFF));
    gpio = pi5 ? 0 : mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base + GPIO_OFF);
    rng = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base + (pi5 ? PI5_RNG_OFF : RNG_OFF));
    prop = nsk_dma_alloc(4096, &prop_phys);
    if (mbox == MAP_FAILED || pm == MAP_FAILED || gpio == MAP_FAILED || prop == MAP_FAILED)
        return 1;                               /* not privileged */

    int chid = ChannelCreate(0);
    if (chid < 0 || rng == MAP_FAILED || nsk_path_attach("/dev/board", chid) < 0 ||
        nsk_path_attach("/dev/random", chid) < 0)
        return 2;
    pthread_setname_np(0, "board");
    if (pi5) {
        uint32_t t[2] = { 0, 0 };
        int fw = property(TAG_GET_TEMP, t, 2);
        if (rp1 && fan_init(rp1) == 0) {
            pthread_t ft;
            pthread_create(&ft, 0, fan_thread, 0);
            pthread_setname_np(ft, "board-fan");
        }
        printf("board: /dev/board ready (Raspberry Pi 5): %s; fan %s\n",
               fw ? "the firmware does not answer the mailbox" : "firmware answers",
               pwm ? "by temperature (fan <0-255>|auto)" : "not driven (no RP1)");
        if (!fw)
            printf("board: %u.%u C\n", t[1] / 1000, (t[1] % 1000) / 100);
        if (!fw && rtc_to_system() == 0) {
            time_t now = time(0);
            char text[40];
            strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S UTC", gmtime(&now));
            printf("board: time from the Pi's own clock: %s\n", text);
        }
    } else {
        led_green(1);                           /* the system is up: green on, red off */
        int red = led_red(0);
        printf("board: /dev/board ready; green LED on, red LED %s\n",
               red ? "unchanged (the firmware did not answer)" : "off");
    }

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
            char line[256];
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
