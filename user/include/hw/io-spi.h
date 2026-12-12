/* SPI, after the SPI framework of QNX SDP 8.0, <hw/io-spi.h>.
 *
 * Applications: open() a device's path (/dev/io-spi/spi0/dev0), then
 * read(), write() and devctl() with the DCMD_SPI_ commands below.
 *
 * Drivers: io-spi, the resource manager (user/spi/io-spi.c), is compiled
 * into the driver: one program, spi-<chip>. It reads spi.conf, makes a
 * spi_bus_t for each [bus] with a spi_dev_t for each [dev], calls the
 * driver's spi_init() for each bus, which fills in bus->funcs, and then
 * calls those functions as the applications ask. One thread per bus.
 *
 * Written from QNX's documentation and from the use an SDP 8.0 driver makes
 * of the framework (the DesignWare SPI driver of the Pi 5 BSP), without
 * QNX's header at hand: names, call signatures and the fields that driver
 * uses follow it; the numbers behind the DCMD_ names and the layout of
 * spi_xchng_t are this system's own. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stdint.h>
#include <stddef.h>
#include <devctl.h>

/* spi_cfg_t.mode */
#define SPI_MODE_WORD_WIDTH_MASK    0xffu       /* bits a word */
#define SPI_MODE_CPOL_1             (1u << 8)   /* the clock rests high */
#define SPI_MODE_CPHA_1             (1u << 9)   /* data is taken on the clock's second edge */
#define SPI_MODE_BODER_MSB          (1u << 10)  /* most significant bit first */
#define SPI_MODE_CSPOL_HIGH         (1u << 11)  /* chip select is active high */
#define SPI_MODE_IDLE_INSERT        (1u << 16)
#define SPI_MODE_NSK_LOOPBACK       (1u << 30)  /* NSK: the controller's output to its own input, a test without wires */

typedef struct { uint32_t mode; uint32_t clock_rate; } spi_cfg_t;
#define SPI_DEV_NAME_LEN    16
#define SPI_DRVR_NAME_LEN   16
typedef struct {
    int         devno;
    char        name[SPI_DEV_NAME_LEN];
    spi_cfg_t   cfg;
    uint32_t    current_clkrate;        /* the rate the controller's divider gives */
} spi_devinfo_t;
typedef struct { uint32_t version; char name[SPI_DRVR_NAME_LEN]; uint32_t verbosity; } spi_drvinfo_t;
#define SPI_VERSION_MAJOR   1
#define SPI_VERSION_MINOR   0
#define SPI_REVISION        0
#define SPI_VERMAJOR_SHIFT  16
#define SPI_VERMINOR_SHIFT  8
#define SPI_VERREV_SHIFT    0

/* DCMD_SPI_DATA_XCHNG: nbytes go out and as many come back in their place */
typedef struct { uint32_t nbytes; uint32_t zero; } spi_xchng_t;      /* the bytes follow */
#define SPI_XCHNG_MAX   4000

#define DCMD_SPI_SET_CONFIG     __DIOT (_DCMD_SPI, 0x11, spi_cfg_t)
#define DCMD_SPI_GET_DRVINFO    __DIOF (_DCMD_SPI, 0x12, spi_drvinfo_t)
#define DCMD_SPI_GET_DEVINFO    __DIOF (_DCMD_SPI, 0x13, spi_devinfo_t)
#define DCMD_SPI_DATA_XCHNG     __DIOTF(_DCMD_SPI, 0x14, spi_xchng_t)

/* ---- the driver's side ---- */
typedef struct { uint32_t mode; uint32_t count; } iofunc_attr_t;    /* NSK has no iofunc layer: a placeholder */
typedef uint64_t dma_addr_t;                                         /* the DMA calls are not used */
typedef struct _spi_dev spi_dev_t;
typedef struct _spi_bus spi_bus_t;
typedef struct _spi_funcs spi_funcs_t;

struct _spi_funcs {
    void (*spi_fini)(void *const hdl);
    void (*drvinfo)(const void *const hdl, spi_drvinfo_t *info);
    void (*devinfo)(const void *const hdl, const spi_dev_t *const spi_dev, spi_devinfo_t *const info);
    /* check cfg, work out spi_dev->devctrl, store it in spi_dev->devinfo.cfg: EOK or an errno value */
    int (*setcfg)(const void *const hdl, spi_dev_t *spi_dev, const spi_cfg_t *const cfg);
    /* chip select active, tnbytes out of buf, rnbytes into buf (the longer of the two is clocked): EOK or errno */
    int (*xfer)(void *const hdl, spi_dev_t *const spi_dev, uint8_t *const buf,
                const uint32_t tnbytes, const uint32_t rnbytes);
    int (*dma_xfer)(void *const hdl, spi_dev_t *spi_dev, dma_addr_t *addr,
                    const uint32_t tnbytes, const uint32_t rnbytes);
    int (*dma_allocbuf)(void *const hdl, dma_addr_t *addr, const uint32_t len);
    int (*dma_freebuf)(void *const hdl, dma_addr_t *addr);
};

/* SPI hardware device structure: one per [dev] of spi.conf */
struct _spi_dev {
    iofunc_attr_t   attr;           /* first, as in QNX */
    int             parent_busno;
    spi_devinfo_t   devinfo;
    uint32_t        devctrl;        /* device control register value, calculated by setcfg */
    int             resmgr_id;
    spi_bus_t       *parent_bus;
    spi_dev_t       *next;
};

typedef struct { struct { int verbosity; } global; } spi_ctrl_t;   /* [globals] of spi.conf */

/* one per [bus] of spi.conf */
struct _spi_bus {
    uint32_t        busno;
    char            name[16];
    uint64_t        pbase;          /* base= */
    int             irq;            /* irq= */
    uint64_t        input_clk;      /* input_clock=, Hz */
    char            *bs;            /* bs=: board specific options for the driver, or NULL */
    char            *dma_init_opts, *dma_attach_opts;
    uint32_t        dma_thld;
    spi_dev_t       *devlist;
    void            *drvhdl;        /* the driver's handle: spi_init() sets it, every function gets it */
    spi_funcs_t     *funcs;         /* io-spi's: spi_init() fills in its entries */
    spi_ctrl_t      *spi_ctrl;
    spi_bus_t       *next;
    int             chid;           /* NSK: the bus's channel */
};

/* For the driver to call from spi_init(), when the controller is ready and
 * the devices configured: makes the path of each device on the list. EOK
 * if at least one was made. */
int spi_create_devs(spi_dev_t *devlist);

/* The log, by severity; said when the severity is within [globals] verbose. */
#define _SLOG_ERROR     2
#define _SLOG_WARNING   3
#define _SLOG_INFO      5
#define _SLOG_DEBUG1    6
#define _SLOG_DEBUG2    7
int spi_slogf(int severity, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Every SPI driver implements this: start the bus's controller, fill in
 * bus->funcs, configure the devices, call spi_create_devs(bus->devlist) and
 * set bus->drvhdl. EOK, or an errno value and the bus is left out. */
int spi_init(spi_bus_t *bus);
#ifdef __cplusplus
}
#endif
