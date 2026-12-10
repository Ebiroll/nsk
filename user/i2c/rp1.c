/*
 * i2c-rp1: the I2C controllers of the Raspberry Pi 5's RP1 (Synopsys
 * DesignWare I2C), as an i2c-master driver in QNX's form: the functions
 * below, handed to the i2c-master library (master.c) by
 * i2c_master_getfuncs(). The library has main() and serves /dev/i2c<unit>.
 *
 *   runio i2c-rp1 <controller base> <unit>
 *
 * init starts unit 1, the bus on the 40 pin header: SDA on pin 3 (GPIO2),
 * SCL on pin 5 (GPIO3), which the board pulls up to 3.3 V. Its controller
 * is at RP1 + 0x74000 (I2C0 at + 0x70000, then every 0x4000 up to I2C6);
 * only for unit 1 does the driver know the pins and switch them over.
 *
 * The controller is polled, not interrupt driven: a transfer keeps the
 * driver's thread busy for its length (0.1 ms a byte at 100 kHz).
 */
#ifdef __USAGE
%C - I2C driver for the Raspberry Pi 5 (RP1), started by init: /dev/i2c1 on header pins 3 (SDA) and 5 (SCL)

runio %C <controller base> <unit>      e.g. runio %C 0x1c00074000 1
From the shell: i2c scan, i2c read <addr> <reg> [n], i2c write <addr> <reg> <byte>..., i2c speed <Hz>
From a program: devctl() with the DCMD_I2C_ commands of <hw/i2c.h>, or the smbus_ calls of <rpi_i2c.h>
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <nsk.h>
#include <pthread.h>
#include <hw/i2c.h>

#define RP1_I2C1        0x074000u       /* offsets within RP1 */
#define RP1_IO_BANK0    0x0d0000u
#define RP1_PADS_BANK0  0x0f0000u
#define RP1_CLK_SYS     200000000u      /* the controller's clock, as the firmware leaves it */

/* DesignWare I2C registers, as word indices */
enum {
    IC_CON = 0x00 / 4, IC_TAR = 0x04 / 4, IC_DATA_CMD = 0x10 / 4,
    IC_SS_SCL_HCNT = 0x14 / 4, IC_SS_SCL_LCNT = 0x18 / 4, IC_FS_SCL_HCNT = 0x1c / 4, IC_FS_SCL_LCNT = 0x20 / 4,
    IC_INTR_MASK = 0x30 / 4, IC_RAW_INTR_STAT = 0x34 / 4, IC_CLR_INTR = 0x40 / 4, IC_CLR_TX_ABRT = 0x54 / 4,
    IC_ENABLE = 0x6c / 4, IC_STATUS = 0x70 / 4, IC_TXFLR = 0x74 / 4, IC_RXFLR = 0x78 / 4, IC_SDA_HOLD = 0x7c / 4,
    IC_TX_ABRT_SOURCE = 0x80 / 4, IC_ENABLE_STATUS = 0x9c / 4, IC_COMP_TYPE = 0xfc / 4,
};
#define CON_MASTER      (1u << 0)
#define CON_SPEED_SS    (1u << 1)
#define CON_SPEED_FS    (2u << 1)
#define CON_10BIT       (1u << 4)
#define CON_RESTART_EN  (1u << 5)
#define CON_SLAVE_OFF   (1u << 6)
#define CMD_READ        (1u << 8)
#define CMD_STOP        (1u << 9)
#define INT_TX_ABRT     (1u << 6)
#define INT_STOP_DET    (1u << 9)
#define ST_ACTIVITY     (1u << 0)
#define ST_TFNF         (1u << 1)       /* room in the transmit FIFO */
#define ST_TFE          (1u << 2)       /* transmit FIFO empty */
#define ST_RFNE         (1u << 3)       /* something in the receive FIFO */
#define ST_MST_ACTIVITY (1u << 5)
#define ABRT_NOACK      0x0fu           /* address or data not acknowledged */
#define ABRT_ARB_LOST   (1u << 12)
#define DW_I2C_TYPE     0x44570140u

typedef struct {
    volatile uint32_t *reg;
    unsigned unit;
    unsigned speed;                     /* Hz */
    unsigned addr, tar;                 /* asked for; in the controller (with the 10 bit flag) */
    int ten, open;                      /* a message is open: sent or read without a stop */
} rp1_dev_t;

static uint64_t now(void) { return ClockTime(); }

static int enable(rp1_dev_t *dev, int on)
{
    dev->reg[IC_ENABLE] = on ? 1 : 0;
    for (uint64_t t = now(); (dev->reg[IC_ENABLE_STATUS] & 1) != (unsigned)on; )
        if (now() - t > 50000000ull)
            return -1;
    return 0;
}

static void timing(rp1_dev_t *dev)
{
    /* high and low times of SCL in clock ticks: 4.0 + 4.7 us standard, 0.6 + 1.3 us fast,
       stretched in proportion for other speeds. The controller adds a few ticks of its own. */
    unsigned period = RP1_CLK_SYS / dev->speed;
    unsigned high = dev->speed > 100000 ? period * 6 / 19 : period * 40 / 87;
    uint32_t con = CON_MASTER | CON_SLAVE_OFF | CON_RESTART_EN | (dev->ten ? CON_10BIT : 0);
    if (dev->speed > 100000) {
        dev->reg[IC_FS_SCL_HCNT] = high - 8;
        dev->reg[IC_FS_SCL_LCNT] = period - high - 1;
        con |= CON_SPEED_FS;
    } else {
        dev->reg[IC_SS_SCL_HCNT] = high - 8;
        dev->reg[IC_SS_SCL_LCNT] = period - high - 1;
        con |= CON_SPEED_SS;
    }
    dev->reg[IC_SDA_HOLD] = RP1_CLK_SYS / 1000000 * 3 / 10;     /* 300 ns */
    dev->reg[IC_CON] = con;
}

/* (re)program the controller: it must be disabled for the address and timing */
static int setup(rp1_dev_t *dev)
{
    if (enable(dev, 0) < 0)
        return -1;
    timing(dev);
    dev->reg[IC_TAR] = dev->addr;
    dev->reg[IC_INTR_MASK] = 0;
    (void)dev->reg[IC_CLR_INTR];
    dev->tar = dev->addr | (dev->ten ? 1u << 31 : 0);
    dev->open = 0;
    return enable(dev, 1);
}

static int rp1_bus_reset(void *hdl)
{
    rp1_dev_t *dev = hdl;
    dev->reg[IC_ENABLE] = 2;                                    /* abort what is going on */
    for (uint64_t t = now(); (dev->reg[IC_ENABLE] & 2) && now() - t < 20000000ull; )
        ;
    (void)dev->reg[IC_CLR_TX_ABRT];
    return setup(dev);
}

static int rp1_set_slave_addr(void *hdl, unsigned int addr, i2c_addrfmt_t fmt)
{
    rp1_dev_t *dev = hdl;
    if (addr > (fmt == I2C_ADDRFMT_10BIT ? 0x3ffu : 0x7fu))
        return -1;
    dev->addr = addr;
    dev->ten = fmt == I2C_ADDRFMT_10BIT;
    return 0;
}

/* before the first byte of a message: the right address in the controller */
static i2c_status_t begin(rp1_dev_t *dev)
{
    unsigned want = dev->addr | (dev->ten ? 1u << 31 : 0);
    if (dev->open && want == dev->tar)
        return 0;                                               /* the message goes on (repeated start) */
    for (uint64_t t = now(); dev->reg[IC_STATUS] & ST_MST_ACTIVITY; )
        if (now() - t > 50000000ull) {
            rp1_bus_reset(dev);
            return I2C_STATUS_BUSY;
        }
    if (want != dev->tar && setup(dev) < 0)
        return I2C_STATUS_ERROR;
    (void)dev->reg[IC_CLR_INTR];
    return 0;
}

/* an abort: why, and the controller cleared for the next message */
static i2c_status_t aborted(rp1_dev_t *dev)
{
    uint32_t why = dev->reg[IC_TX_ABRT_SOURCE];
    (void)dev->reg[IC_CLR_TX_ABRT];
    while (dev->reg[IC_STATUS] & ST_RFNE)
        (void)dev->reg[IC_DATA_CMD];
    dev->open = 0;
    return why & ABRT_NOACK ? I2C_STATUS_NACK : why & ABRT_ARB_LOST ? I2C_STATUS_ARBL : I2C_STATUS_ERROR;
}

static i2c_status_t timed_out(rp1_dev_t *dev)
{
    rp1_bus_reset(dev);                                         /* a line held low, or no clock */
    return I2C_STATUS_ERROR;
}

/* when the last byte is on its way: until it is out and, with a stop, the bus free */
static i2c_status_t finish(rp1_dev_t *dev, unsigned stop, uint64_t t, uint64_t limit)
{
    for (;;) {
        uint32_t raw = dev->reg[IC_RAW_INTR_STAT], st = dev->reg[IC_STATUS];
        if (raw & INT_TX_ABRT)
            return aborted(dev);
        if ((st & ST_TFE) && (stop ? (raw & INT_STOP_DET) && !(st & ST_MST_ACTIVITY) : 1))
            break;
        if (now() - t > limit)
            return timed_out(dev);
    }
    if (!stop) {                                                /* the last byte needs its time on the wire */
        for (uint64_t w = now(); now() - w < 12 * 1000000000ull / dev->speed; )
            if (dev->reg[IC_RAW_INTR_STAT] & INT_TX_ABRT)
                return aborted(dev);
    }
    dev->open = !stop;
    return I2C_STATUS_DONE;
}

static i2c_status_t rp1_send(void *hdl, void *buf, unsigned int len, unsigned int stop)
{
    rp1_dev_t *dev = hdl;
    const uint8_t *p = buf;
    i2c_status_t s = begin(dev);
    if (s || !len)
        return s ? s : I2C_STATUS_DONE;
    uint64_t t = now(), limit = 100000000ull + (uint64_t)len * 20 * 1000000000ull / dev->speed;
    for (unsigned i = 0; i < len; ) {
        if (dev->reg[IC_RAW_INTR_STAT] & INT_TX_ABRT)
            return aborted(dev);
        if (dev->reg[IC_STATUS] & ST_TFNF) {
            dev->reg[IC_DATA_CMD] = p[i] | (stop && i == len - 1 ? CMD_STOP : 0);
            i++;
        } else if (now() - t > limit) {
            return timed_out(dev);
        }
    }
    return finish(dev, stop, t, limit);
}

static i2c_status_t rp1_recv(void *hdl, void *buf, unsigned int len, unsigned int stop)
{
    rp1_dev_t *dev = hdl;
    uint8_t *p = buf;
    i2c_status_t s = begin(dev);
    if (s || !len)
        return s ? s : I2C_STATUS_DONE;
    uint64_t t = now(), limit = 100000000ull + (uint64_t)len * 20 * 1000000000ull / dev->speed;
    unsigned asked = 0, got = 0;
    while (got < len) {
        if (dev->reg[IC_RAW_INTR_STAT] & INT_TX_ABRT)
            return aborted(dev);
        if (asked < len && asked - got < 8 && (dev->reg[IC_STATUS] & ST_TFNF)) {    /* a read command a byte */
            dev->reg[IC_DATA_CMD] = CMD_READ | (stop && asked == len - 1 ? CMD_STOP : 0);
            asked++;
        }
        if (dev->reg[IC_STATUS] & ST_RFNE)
            p[got++] = (uint8_t)dev->reg[IC_DATA_CMD];
        else if (now() - t > limit)
            return timed_out(dev);
    }
    return finish(dev, stop, t, limit);
}

static int rp1_set_bus_speed(void *hdl, unsigned int speed, unsigned int *ospeed)
{
    rp1_dev_t *dev = hdl;
    if (speed < 10000 || speed > 400000)
        return -1;                                              /* and the speed stays as it was */
    dev->speed = speed;
    if (setup(dev) < 0)
        return -1;
    if (ospeed)
        *ospeed = speed;
    return 0;
}

static int rp1_version_info(i2c_libversion_t *version)
{
    version->major = I2CLIB_VERSION_MAJOR;
    version->minor = I2CLIB_VERSION_MINOR;
    version->revision = I2CLIB_REVISION;
    return 0;
}

static int rp1_driver_info(void *hdl, i2c_driver_info_t *info)
{
    (void)hdl;
    info->speed_mode = I2C_SPEED_STANDARD | I2C_SPEED_FAST;
    info->addr_mode = I2C_ADDRFMT_7BIT | I2C_ADDRFMT_10BIT;
    info->verbosity = 0;
    info->reserved = 0;
    return 0;
}

static void *rp1_init(int argc, char *argv[])
{
    static rp1_dev_t dev;
    uint64_t base = argc > 1 ? strtoul(argv[1], 0, 0) : 0;
    dev.unit = argc > 2 ? (unsigned)strtoul(argv[2], 0, 0) : 1;
    pthread_setname_np(0, "i2c-rp1");
    if (!base) {
        printf("i2c-rp1: usage: runio i2c-rp1 <controller base> <unit>\n");
        return 0;
    }
    dev.reg = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base);
    if ((void *)dev.reg == MAP_FAILED || dev.reg[IC_COMP_TYPE] != DW_I2C_TYPE)
        return 0;                                               /* not there (QEMU): say nothing at boot */
    if (dev.unit == 1) {                                        /* GPIO2 and 3 to I2C1 (function a3), inputs on */
        uint64_t rp1 = base - RP1_I2C1;
        volatile uint32_t *io = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, rp1 + RP1_IO_BANK0);
        volatile uint32_t *pads = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, rp1 + RP1_PADS_BANK0);
        if ((void *)io == MAP_FAILED || (void *)pads == MAP_FAILED)
            return 0;
        for (unsigned pin = 2; pin <= 3; pin++) {
            pads[1 + pin] = (pads[1 + pin] & ~((1u << 7) | (1u << 2))) | (1u << 6) | (1u << 3) | (1u << 1);
            io[pin * 2 + 1] = (io[pin * 2 + 1] & ~0x1fu) | 3;   /* pad: output on, input on, pull-up, Schmitt */
        }
    }
    dev.speed = 100000;
    dev.addr = 0x08;
    if (setup(&dev) < 0) {
        printf("i2c-rp1: the controller at %s does not start\n", argv[1]);
        return 0;
    }
    printf("i2c-rp1: /dev/i2c%u, 100 kHz%s\n", dev.unit, dev.unit == 1 ? ", SDA pin 3 (GPIO2), SCL pin 5 (GPIO3)" : "");
    return &dev;
}

static void rp1_fini(void *hdl)
{
    enable(hdl, 0);
}

int i2c_master_getfuncs(i2c_master_funcs_t *funcs, int tabsize)
{
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, init, rp1_init, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, fini, rp1_fini, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, send, rp1_send, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, recv, rp1_recv, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, set_slave_addr, rp1_set_slave_addr, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, set_bus_speed, rp1_set_bus_speed, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, version_info, rp1_version_info, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, driver_info, rp1_driver_info, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, bus_reset, rp1_bus_reset, tabsize);
    return 0;
}
