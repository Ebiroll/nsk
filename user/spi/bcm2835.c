/*
 * spi-bcm2835: SPI0 of the Raspberry Pi 4 (BCM2711; the controller is the
 * BCM2835's), as an SPI driver in the form of QNX SDP 8.0's SPI framework:
 * spi_init() and the functions of its spi_funcs_t, called by io-spi, the
 * resource manager compiled in with it (io-spi.c), which has main(), reads
 * spi.conf and serves /dev/io-spi/spi0/dev0 and dev1.
 *
 *   runio spi-bcm2835 0xfe204000 0        ("start spi" does this)
 *
 * Bus 0 is SPI0 on the 40 pin header:
 *   MOSI pin 19 (GPIO10), MISO pin 21 (GPIO9), SCLK pin 23 (GPIO11),
 *   devno 0: CE0 pin 24 (GPIO8), devno 1: CE1 pin 26 (GPIO7).
 *
 * The chip selects are driven as plain outputs, as Linux does and as
 * spi-rp1 does: the controller's own cannot stay low between two calls.
 * The controller is polled: a transfer keeps the driver's thread busy for
 * its length. Words are 8 bits, most significant bit first.
 *
 * The clock is the VPU's core clock divided by an even number. The core
 * clock is taken as 500 MHz, what the firmware sets on a Pi 4 (not with
 * hdmi_enable_4kp60=1 or a core_freq of one's own in config.txt: then
 * every rate is off by that factor). input_clock of spi.conf is RP1's and
 * is not used here. There is no loopback inside the controller: "spi
 * loopback" needs a wire from pin 19 to pin 21.
 *
 * Registers: BCM2711 ARM Peripherals, chapter 9 (SPI), chapter 5 (GPIO).
 */
#ifdef __USAGE
%C - SPI driver for the Raspberry Pi 4 (SPI0) with io-spi: /dev/io-spi/spi0/dev0 and dev1

runio %C 0xfe204000 0                  ("start spi" does this)
Buses and devices are in /etc/system/config/spi/spi.conf, as in QNX's SPI framework;
a file /sd/spi.conf is used instead if there is one (in place of QNX's -c config_file).
Pins: MOSI 19, MISO 21, SCLK 23, CE0 24 (dev0), CE1 26 (dev1)
From the shell: spi <devno> <byte>..., spi speed <devno> <Hz> [mode 0-3];
spi loopback with a wire from pin 19 to pin 21
From a program: open("/dev/io-spi/spi0/dev0"), read(), write(), devctl() with DCMD_SPI_SET_CONFIG,
DCMD_SPI_GET_DEVINFO, DCMD_SPI_GET_DRVINFO, DCMD_SPI_DATA_XCHNG of <hw/io-spi.h>
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <nsk.h>
#include <pthread.h>
#include <hw/io-spi.h>

#define SPI0_BASE       0xfe204000ull
#define GPIO_BASE       0xfe200000ull
#define CORE_CLOCK      500000000u

enum { CS = 0x00 / 4, FIFO = 0x04 / 4, CLK = 0x08 / 4, DLEN = 0x0c / 4 };
#define CS_CPHA         (1u << 2)
#define CS_CPOL         (1u << 3)
#define CS_CLEAR        (3u << 4)       /* empty both FIFOs */
#define CS_TA           (1u << 7)       /* transfer active */
#define CS_DONE         (1u << 16)
#define CS_RXD          (1u << 17)      /* the receive FIFO holds a byte */
#define CS_TXD          (1u << 18)      /* the transmit FIFO takes a byte */
#define FIFO_KEEP       12              /* bytes under way at most: the receive FIFO never overflows */

enum { GPFSEL0 = 0x00 / 4, GPSET0 = 0x1c / 4, GPCLR0 = 0x28 / 4, GPPULL0 = 0xe4 / 4 };

#define NCS 2
typedef struct {
    volatile uint32_t *reg, *gpio;
    spi_ctrl_t *spi_ctrl;
    int cs_pin[NCS];                    /* by devno */
} bcm_spi_t;

static void cs(bcm_spi_t *drv, const spi_dev_t *dev, int active)
{
    int high = !!(dev->devinfo.cfg.mode & SPI_MODE_CSPOL_HIGH) == !!active;
    drv->gpio[high ? GPSET0 : GPCLR0] = 1u << drv->cs_pin[dev->devinfo.devno];
}

static uint32_t divider(uint32_t rate)
{
    uint32_t div = (CORE_CLOCK + rate - 1) / rate;
    div = (div + 1) & ~1u;                                      /* even, and never faster than asked for */
    return div < 2 ? 2 : div;
}

static int bcm_setcfg(const void *const hdl, spi_dev_t *spi_dev, const spi_cfg_t *const cfg)
{
    if (spi_dev->devinfo.devno >= NCS)
        return EINVAL;
    if ((cfg->mode & SPI_MODE_WORD_WIDTH_MASK) != 8 || !(cfg->mode & SPI_MODE_BODER_MSB) ||
        (cfg->mode & SPI_MODE_NSK_LOOPBACK) || cfg->clock_rate < CORE_CLOCK / 65534 + 1 || cfg->clock_rate > 50000000)
        return EINVAL;                                          /* 8 bits, MSB first, 7630 Hz to 50 MHz */
    spi_dev->devinfo.cfg = *cfg;
    spi_dev->devinfo.current_clkrate = CORE_CLOCK / divider(cfg->clock_rate);
    spi_dev->devctrl = (cfg->mode & SPI_MODE_CPHA_1 ? CS_CPHA : 0) | (cfg->mode & SPI_MODE_CPOL_1 ? CS_CPOL : 0);
    cs((bcm_spi_t *)(uintptr_t)hdl, spi_dev, 0);
    return EOK;
}

static int bcm_xfer(void *const hdl, spi_dev_t *const spi_dev, uint8_t *const buf,
                    const uint32_t tnbytes, const uint32_t rnbytes)
{
    bcm_spi_t *drv = hdl;
    volatile uint32_t *r = drv->reg;
    uint32_t n = tnbytes > rnbytes ? tnbytes : rnbytes, div = divider(spi_dev->devinfo.cfg.clock_rate);
    r[CS] = spi_dev->devctrl | CS_CLEAR;                        /* the clock at its idle level before the select */
    r[CLK] = div;
    cs(drv, spi_dev, 1);
    r[CS] = spi_dev->devctrl | CS_TA;

    /* 9 clocks a byte: the controller pauses one after each */
    uint64_t start = ClockTime(), limit = 100000000ull + (uint64_t)n * 18 * 1000000000ull / (CORE_CLOCK / div);
    uint32_t sent = 0, got = 0;
    while (got < n) {
        uint32_t s = r[CS];
        if (sent < n && sent - got < FIFO_KEEP && (s & CS_TXD)) {
            r[FIFO] = sent < tnbytes ? buf[sent] : 0;           /* zeros clock a read */
            sent++;
        }
        if (s & CS_RXD) {                                       /* a byte in for every byte out */
            uint8_t in = (uint8_t)r[FIFO];
            if (got < rnbytes)
                buf[got] = in;
            got++;
        } else if (ClockTime() - start > limit) {
            break;
        }
    }
    while (!(r[CS] & CS_DONE) && ClockTime() - start < limit)
        ;
    r[CS] = spi_dev->devctrl;                                   /* transfer over: the clock stays at its idle level */
    cs(drv, spi_dev, 0);
    return got < n ? EIO : EOK;                                 /* EIO: the controller does not clock */
}

static void bcm_drvinfo(const void *const hdl, spi_drvinfo_t *info)
{
    const bcm_spi_t *drv = hdl;
    info->version = (SPI_VERSION_MAJOR << SPI_VERMAJOR_SHIFT) | (SPI_VERSION_MINOR << SPI_VERMINOR_SHIFT) |
                    (SPI_REVISION << SPI_VERREV_SHIFT);
    strcpy(info->name, "BCM2835 SPI");
    info->verbosity = (uint32_t)drv->spi_ctrl->global.verbosity;
}

static void bcm_devinfo(const void *const hdl, const spi_dev_t *const spi_dev, spi_devinfo_t *const info)
{
    (void)hdl;
    *info = spi_dev->devinfo;                                   /* current_clkrate is the true rate */
}

static void bcm_fini(void *const hdl)
{
    ((bcm_spi_t *)hdl)->reg[CS] = CS_CLEAR;
}

/* function: 0 input, 1 output, 4 alternate function 0; pull: 0 none, 1 up, 2 down */
static void pin(volatile uint32_t *gpio, unsigned n, unsigned function, unsigned pull)
{
    gpio[GPFSEL0 + n / 10] = (gpio[GPFSEL0 + n / 10] & ~(7u << (n % 10 * 3))) | function << (n % 10 * 3);
    gpio[GPPULL0 + n / 16] = (gpio[GPPULL0 + n / 16] & ~(3u << (n % 16 * 2))) | pull << (n % 16 * 2);
}

int spi_init(spi_bus_t *bus)
{
    static bcm_spi_t drv;
    pthread_setname_np(0, "spi-bcm2835");
    if (bus->busno != 0 || bus->pbase != SPI0_BASE || drv.reg) {
        spi_slogf(_SLOG_ERROR, "spi-bcm2835: bus %u of spi.conf: only bus 0 at 0xfe204000 (SPI0, the header) is known "
                  "to this driver: runio spi-bcm2835 0xfe204000 0", bus->busno);
        return ENODEV;
    }
    drv.spi_ctrl = bus->spi_ctrl;
    drv.reg = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, SPI0_BASE);
    drv.gpio = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, GPIO_BASE);
    if ((void *)drv.reg == MAP_FAILED || (void *)drv.gpio == MAP_FAILED)
        return ENOMEM;
    drv.cs_pin[0] = 8;
    drv.cs_pin[1] = 7;
    drv.reg[CS] = CS_CLEAR;
    for (unsigned d = 0; d < NCS; d++) {
        drv.gpio[GPSET0] = 1u << drv.cs_pin[d];                 /* high, before the pin is an output */
        pin(drv.gpio, (unsigned)drv.cs_pin[d], 1, 1);
    }
    pin(drv.gpio, 9, 4, 2);                                     /* MISO (pulled down: reads 0 with nothing there), */
    pin(drv.gpio, 10, 4, 0);                                    /* MOSI, SCLK: alternate function 0 */
    pin(drv.gpio, 11, 4, 0);
    bus->funcs->spi_fini = bcm_fini;
    bus->funcs->drvinfo = bcm_drvinfo;
    bus->funcs->devinfo = bcm_devinfo;
    bus->funcs->setcfg = bcm_setcfg;
    bus->funcs->xfer = bcm_xfer;
    bus->funcs->dma_xfer = NULL;
    bus->funcs->dma_allocbuf = NULL;
    bus->funcs->dma_freebuf = NULL;

    /* each device as spi.conf has it; one the controller cannot do is taken off the list */
    for (spi_dev_t **d = &bus->devlist; *d; ) {
        spi_cfg_t cfg = (*d)->devinfo.cfg;
        if (bcm_setcfg(&drv, *d, &cfg) != EOK) {
            spi_slogf(_SLOG_ERROR, "spi-bcm2835: %s/%s: devno 0 or 1, 8 bit words, MSB first, 7630 Hz to 50 MHz: left out",
                      bus->name, (*d)->devinfo.name);
            *d = (*d)->next;
        } else {
            d = &(*d)->next;
        }
    }
    int status = bus->devlist ? spi_create_devs(bus->devlist) : ENODEV;     /* the devices' paths */
    if (status != EOK) {
        bcm_fini(&drv);
        return status;
    }
    printf("spi-bcm2835: /dev/io-spi/%s, MOSI 19, MISO 21, SCLK 23, CE0 24, CE1 26\n", bus->name);
    bus->drvhdl = &drv;
    return EOK;
}
