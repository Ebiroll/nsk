/*
 * spi-rp1: the SPI controllers of the Raspberry Pi 5's RP1 (Synopsys
 * DesignWare SSI), as an SPI driver in the form of QNX SDP 8.0's SPI
 * framework: spi_init() and the functions of its spi_funcs_t, called by
 * io-spi, the resource manager compiled in with it (io-spi.c), which has
 * main(), reads spi.conf and serves /dev/io-spi/spi0/dev0 and dev1.
 *
 *   runio spi-rp1 [controller base [busno]]
 *
 * init starts it for bus 0, SPI0 on the 40 pin header (RP1 + 0x50000):
 *   MOSI pin 19 (GPIO10), MISO pin 21 (GPIO9), SCLK pin 23 (GPIO11),
 *   devno 0: CE0 pin 24 (GPIO8), devno 1: CE1 pin 26 (GPIO7).
 * Only for bus 0 does the driver know the pins.
 *
 * The chip selects are driven as plain outputs, as Linux does on the Pi:
 * the controller's own would rise whenever its FIFO runs empty. The
 * controller is polled: a transfer keeps the driver's thread busy for its
 * length. Words are 8 bits, most significant bit first; a device starts
 * as spi.conf says, until DCMD_SPI_SET_CONFIG says otherwise.
 */
#ifdef __USAGE
%C - SPI driver for the Raspberry Pi 5 (RP1) with io-spi, started by init: /dev/io-spi/spi0/dev0 and dev1

runio %C [controller base [busno]]     e.g. runio %C 0x1c00050000 0; without: base= of spi.conf
Buses and devices are in /etc/system/config/spi/spi.conf, as in QNX's SPI framework;
a file /sd/spi.conf is used instead if there is one (in place of QNX's -c config_file).
Pins: MOSI 19, MISO 21, SCLK 23, CE0 24 (dev0), CE1 26 (dev1)
From the shell: spi loopback, spi <devno> <byte>..., spi speed <devno> <Hz> [mode 0-3]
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

#define RP1_SPI0        0x050000u       /* offsets within RP1 */
#define RP1_IO_BANK0    0x0d0000u
#define RP1_RIO0        0x0e0000u       /* the pins as plain outputs: OUT 0, OE 4, IN 8 */
#define RP1_PADS_BANK0  0x0f0000u
#define RIO_SET         (0x2000 / 4)    /* writes here set bits, */
#define RIO_CLR         (0x3000 / 4)    /* here clear them */

/* DesignWare SSI registers, as word indices */
enum {
    CTRLR0 = 0x00 / 4, CTRLR1 = 0x04 / 4, SSIENR = 0x08 / 4, SER = 0x10 / 4, BAUDR = 0x14 / 4,
    TXFLR = 0x20 / 4, RXFLR = 0x24 / 4, SR = 0x28 / 4, IMR = 0x2c / 4, ICR = 0x48 / 4, DR = 0x60 / 4,
    SSI_VERSION = 0x5c / 4,
};
#define C0_SCPH         (1u << 6)
#define C0_SCPOL        (1u << 7)
#define C0_SRL          (1u << 11)      /* loop back inside */
#define C0_DFS32(bits)  (((bits) - 1u) << 16)
#define SR_BUSY         (1u << 0)
#define SR_TFNF         (1u << 1)
#define SR_RFNE         (1u << 3)
#define FIFO_KEEP       8               /* words under way at most: the receive FIFO never overflows */

#define NCS 2
typedef struct {
    volatile uint32_t *reg, *rio;
    uint32_t clk;                       /* input_clock of spi.conf */
    spi_ctrl_t *spi_ctrl;
    int cs_pin[NCS];                    /* by devno */
} rp1_spi_t;

static void cs(rp1_spi_t *drv, const spi_dev_t *dev, int active)
{
    int high = !!(dev->devinfo.cfg.mode & SPI_MODE_CSPOL_HIGH) == !!active;
    drv->rio[high ? RIO_SET : RIO_CLR] = 1u << drv->cs_pin[dev->devinfo.devno];
}

static uint32_t divider(const rp1_spi_t *drv, uint32_t rate)
{
    uint32_t div = (drv->clk + rate - 1) / rate;
    return (div + 1) & ~1u;                                     /* even, and never faster than asked for */
}

static int rp1_setcfg(const void *const hdl, spi_dev_t *spi_dev, const spi_cfg_t *const cfg)
{
    const rp1_spi_t *drv = hdl;
    if (spi_dev->devinfo.devno >= NCS)
        return EINVAL;
    if ((cfg->mode & SPI_MODE_WORD_WIDTH_MASK) != 8 || !(cfg->mode & SPI_MODE_BODER_MSB) ||
        cfg->clock_rate < drv->clk / 65534 + 1 || cfg->clock_rate > 50000000)
        return EINVAL;                                          /* 8 bits, MSB first, 3052 Hz to 50 MHz */
    spi_dev->devinfo.cfg = *cfg;
    spi_dev->devinfo.current_clkrate = drv->clk / divider(drv, cfg->clock_rate);
    spi_dev->devctrl = C0_DFS32(8) | 7u | (cfg->mode & SPI_MODE_CPHA_1 ? C0_SCPH : 0) |
                       (cfg->mode & SPI_MODE_CPOL_1 ? C0_SCPOL : 0) | (cfg->mode & SPI_MODE_NSK_LOOPBACK ? C0_SRL : 0);
    cs((rp1_spi_t *)(uintptr_t)drv, spi_dev, 0);
    return EOK;
}

static int rp1_xfer(void *const hdl, spi_dev_t *const spi_dev, uint8_t *const buf,
                    const uint32_t tnbytes, const uint32_t rnbytes)
{
    rp1_spi_t *drv = hdl;
    volatile uint32_t *r = drv->reg;
    uint32_t n = tnbytes > rnbytes ? tnbytes : rnbytes, div = divider(drv, spi_dev->devinfo.cfg.clock_rate);
    r[SSIENR] = 0;                                              /* settings change only while it is off */
    r[CTRLR0] = spi_dev->devctrl;
    r[BAUDR] = div;
    r[IMR] = 0;
    r[SER] = 1;                                                 /* its own select line, on no pin: lets it run */
    r[SSIENR] = 1;
    cs(drv, spi_dev, 1);

    uint64_t start = ClockTime(), limit = 100000000ull + (uint64_t)n * 16 * 1000000000ull / (drv->clk / div);
    uint32_t sent = 0, got = 0;
    while (got < n) {
        uint32_t sr = r[SR];
        if (sent < n && sent - got < FIFO_KEEP && (sr & SR_TFNF)) {
            r[DR] = sent < tnbytes ? buf[sent] : 0;             /* zeros clock a read */
            sent++;
        }
        if (sr & SR_RFNE) {                                     /* a word in for every word out */
            uint8_t in = (uint8_t)r[DR];
            if (got < rnbytes)
                buf[got] = in;
            got++;
        } else if (ClockTime() - start > limit) {
            break;
        }
    }
    while ((r[SR] & SR_BUSY) && ClockTime() - start < limit)
        ;
    cs(drv, spi_dev, 0);
    r[SSIENR] = 0;
    return got < n ? EIO : EOK;                                 /* EIO: the controller does not clock */
}

static void rp1_drvinfo(const void *const hdl, spi_drvinfo_t *info)
{
    const rp1_spi_t *drv = hdl;
    info->version = (SPI_VERSION_MAJOR << SPI_VERMAJOR_SHIFT) | (SPI_VERSION_MINOR << SPI_VERMINOR_SHIFT) |
                    (SPI_REVISION << SPI_VERREV_SHIFT);
    strcpy(info->name, "RP1 DW SPI");
    info->verbosity = (uint32_t)drv->spi_ctrl->global.verbosity;
}

static void rp1_devinfo(const void *const hdl, const spi_dev_t *const spi_dev, spi_devinfo_t *const info)
{
    (void)hdl;
    *info = spi_dev->devinfo;                                   /* current_clkrate is the true rate */
}

static void rp1_fini(void *const hdl)
{
    ((rp1_spi_t *)hdl)->reg[SSIENR] = 0;
}

static void pin(volatile uint32_t *io, volatile uint32_t *pads, unsigned n, unsigned function, int pull_up)
{
    /* pad: output on, input on, no pull or pull-up */
    pads[1 + n] = (pads[1 + n] & ~((1u << 7) | (1u << 3) | (1u << 2))) | (1u << 6) | (pull_up ? 1u << 3 : 0);
    io[n * 2 + 1] = (io[n * 2 + 1] & ~0x1fu) | function;
}

int spi_init(spi_bus_t *bus)
{
    static rp1_spi_t drv;
    pthread_setname_np(0, "spi-rp1");
    if (bus->busno != 0 || !bus->pbase || drv.reg) {
        spi_slogf(_SLOG_ERROR, "spi-rp1: bus %u of spi.conf: only bus 0 (SPI0, the header) is known to this driver",
                  bus->busno);
        return ENODEV;
    }
    uint64_t rp1 = bus->pbase - RP1_SPI0;
    drv.clk = (uint32_t)bus->input_clk;
    drv.spi_ctrl = bus->spi_ctrl;
    drv.reg = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, bus->pbase);
    if ((void *)drv.reg == MAP_FAILED || !drv.reg[SSI_VERSION] || drv.reg[SSI_VERSION] == 0xffffffffu)
        return ENODEV;                                          /* not there (QEMU): say nothing at boot */
    volatile uint32_t *io = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, rp1 + RP1_IO_BANK0);
    volatile uint32_t *pads = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, rp1 + RP1_PADS_BANK0);
    drv.rio = mmap_device_memory(0, 0x4000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, rp1 + RP1_RIO0);
    if ((void *)io == MAP_FAILED || (void *)pads == MAP_FAILED || (void *)drv.rio == MAP_FAILED)
        return ENOMEM;
    drv.cs_pin[0] = 8;
    drv.cs_pin[1] = 7;
    drv.reg[SSIENR] = 0;
    for (unsigned d = 0; d < NCS; d++) {
        drv.rio[RIO_SET] = 1u << drv.cs_pin[d];                 /* high, */
        drv.rio[RIO_SET + 1] = 1u << drv.cs_pin[d];             /* and an output (OE), */
        pin(io, pads, (unsigned)drv.cs_pin[d], 5, 1);           /* before the pin is given to it (function a5) */
    }
    pin(io, pads, 9, 0, 0);                                     /* MISO, MOSI, SCLK: function a0 */
    pin(io, pads, 10, 0, 0);
    pin(io, pads, 11, 0, 0);
    bus->funcs->spi_fini = rp1_fini;
    bus->funcs->drvinfo = rp1_drvinfo;
    bus->funcs->devinfo = rp1_devinfo;
    bus->funcs->setcfg = rp1_setcfg;
    bus->funcs->xfer = rp1_xfer;
    bus->funcs->dma_xfer = NULL;
    bus->funcs->dma_allocbuf = NULL;
    bus->funcs->dma_freebuf = NULL;

    /* each device as spi.conf has it; one the controller cannot do is taken off the list */
    for (spi_dev_t **d = &bus->devlist; *d; ) {
        spi_cfg_t cfg = (*d)->devinfo.cfg;
        if (rp1_setcfg(&drv, *d, &cfg) != EOK) {
            spi_slogf(_SLOG_ERROR, "spi-rp1: %s/%s: devno 0 or 1, 8 bit words, MSB first, 3052 Hz to 50 MHz: left out",
                      bus->name, (*d)->devinfo.name);
            *d = (*d)->next;
        } else {
            d = &(*d)->next;
        }
    }
    int status = bus->devlist ? spi_create_devs(bus->devlist) : ENODEV;     /* the devices' paths */
    if (status != EOK) {
        rp1_fini(&drv);
        return status;
    }
    uint32_t v = drv.reg[SSI_VERSION];
    printf("spi-rp1: /dev/io-spi/%s (DesignWare SSI %c.%c%c), MOSI 19, MISO 21, SCLK 23, CE0 24, CE1 26\n", bus->name,
           (int)(v >> 24 & 0x7f), (int)(v >> 16 & 0x7f), (int)(v >> 8 & 0x7f));
    bus->drvhdl = &drv;
    return EOK;
}
