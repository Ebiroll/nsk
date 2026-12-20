#include "kernel.h"

#ifdef MIC_DIN
#include "iomsg.h"
#include "s31_media.h"

int board_power(void)
{
    /* Espressif programs major.minor into eFuse USER_DATA. */
    if ((REG(0x20715088) & 0xffff) == 0x100) {
        kprintf("Mosaico CoreBoard V1.0 pinout is not supported\n");
        return -ENODEV;
    }
    pin_level(LCD_POWER_N, 0);
    pin_output(LCD_POWER_N, SIG_GPIO);
    delay(10);
    return 0;
}

void *media_alloc(size_t bytes)
{
    uint64_t flags = irq_save();
    kernel_lock();
    void *p = kmalloc(bytes);
    kernel_unlock();
    irq_restore(flags);
    return p;
}

void media_free(void *p)
{
    uint64_t flags = irq_save();
    kernel_lock();
    kfree(p);
    kernel_unlock();
    irq_restore(flags);
}

int media_irq_attach(struct media_irq *q, unsigned source)
{
    struct sigevent ev;
    q->chid = ChannelCreate(0);
    if (q->chid < 1) return -EAGAIN;
    int coid = ConnectAttach(0, 0, q->chid, 0, 0);
    if (coid < 1) return -EAGAIN;
    SIGEV_PULSE_INIT(&ev, coid, 20, 1, 0);
    q->irq = InterruptAttachEvent(32 + source, &ev, 0);
    return q->irq < 0 ? q->irq : 0;
}

int media_irq_wait(struct media_irq *q, unsigned ms)
{
    struct _pulse pulse;
    uint64_t ns = ms * 1000000ULL;
    TimerTimeout(2, _NTO_TIMEOUT_RECEIVE, 0, &ns, 0);
    return MsgReceive(q->chid, &pulse, sizeof(pulse), 0);
}

void media_irq_rearm(struct media_irq *q)
{
    InterruptUnmask(q->irq, q->irq);
}

struct served { const struct media_device *dev; int chid; };

static void *serve(void *arg)
{
    struct served s = *(struct served *)arg;
    media_free(arg);
    int owner = 0;
    union {
        uint16_t type;
        struct _pulse pulse;
        struct _io_read read;
        char path[sizeof(struct _io_connect) + NAME_LEN];
    } req;
    for (;;) {
        struct _msg_info mi;
        int id = MsgReceive(s.chid, &req, sizeof(req), &mi);
        if (!id && owner && req.pulse.code == _PULSE_CODE_DISCONNECT && req.pulse.value.sival_int == owner) {
            s.dev->close();                     /* a program ended with the device open */
            owner = 0;
        }
        if (id <= 0) continue;
        int rc = -EINVAL;
        const void *data = 0;
        if (mi.msglen < 2) rc = -EINVAL;
        else if (req.type == _IO_CONNECT) {
            rc = owner ? -EBUSY : s.dev->open();
            if (!rc) owner = mi.coid;
        } else if (mi.coid != owner) rc = -EBADF;
        else if (req.type == _IO_CLOSE) {
            s.dev->close();
            owner = rc = 0;
        } else if (req.type == _IO_READ && mi.msglen >= (int)sizeof(req.read)) {
            unsigned n = req.read.nbytes;
            if (n > (unsigned)mi.dstmsglen) n = mi.dstmsglen;
            rc = n ? s.dev->read(n, &data) : 0;
        }
        MsgReply(id, rc, rc > 0 ? data : 0, rc > 0 ? rc : 0);
    }
}

int media_start(const struct media_device *dev)
{
    struct served *s = media_alloc(sizeof(*s));
    if (!s) return -ENOMEM;
    *s = (struct served){dev, ChannelCreate(0)};
    if (s->chid < 1 || nsk_path_attach(dev->path, s->chid) < 0) return -EAGAIN;
    struct _thread_attr attr = { .__stacksize = MIN_STACK,
                                 .__param.sched_priority = 20 };
    int tid = ThreadCreate(0, serve, s, &attr);
    if (tid < 1) return -EAGAIN;
    pthread_setname_np(tid, dev->thread);
    return 0;
}

/* ---- I2C master ---- */
#define I2C(port, off) REG(0x20385000u + 0x1000 * (port) + (off))
enum { RESTART = 6 << 11, WRITE = 1 << 11 | 1 << 8, READ = 3 << 11,
       STOP = 2 << 11, NACK = 1 << 10 };
#define CONTROL ((1 << 4) | (1 << 8))       /* master, register clock */

int i2c_init(unsigned port, unsigned sda, unsigned scl)
{
    uintptr_t clock = 0x205870dc + 4 * port;
    REG(clock) |= 1;
    REG(clock) |= 2;
    REG(clock) &= ~2u;
    /* 40 MHz XTAL, undivided. */
    reg_field(clock, (1 << 3) | (255 << 5), 1 << 4);
    pin_open_drain(scl, 68 + 2 * port);
    pin_open_drain(sda, 69 + 2 * port);
    GPIO(0x2f4 + 4 * (68 + 2 * port)) = scl | (1 << 9);
    GPIO(0x2f4 + 4 * (69 + 2 * port)) = sda | (1 << 9);
    I2C(port, 4) = CONTROL;
    I2C(port, 0x18) = 1 << 14;      /* FIFO access with byte counts */
    I2C(port, 0x00) = 199;
    I2C(port, 0x38) = 102 | (98 << 9);
    I2C(port, 0x30) = 49;
    I2C(port, 0x34) = 99;
    I2C(port, 0x40) = I2C(port, 0x44) = 199;
    I2C(port, 0x48) = I2C(port, 0x4c) = 199;
    I2C(port, 0x0c) = 12 | (1 << 5);
    I2C(port, 4) |= 1 << 11;
    return 0;
}

static int finish(unsigned port)
{
    I2C(port, 0x24) = ~0u;
    I2C(port, 4) |= 1 << 11;
    I2C(port, 4) |= 1 << 5;
    uint64_t start = ClockTime();
    for (;;) {
        unsigned raw = I2C(port, 0x20);
        if (raw & (1 << 10)) return -ENXIO;
        if (raw & ((1 << 5) | (1 << 8))) return -EIO;
        if (raw & (1 << 7)) return 0;
        if (ClockTime() - start > 20000000) return -ETIMEDOUT;
    }
}

static int transfer(unsigned port)
{
    int rc = finish(port);
    if (!rc) return 0;
    if (rc == -ENXIO) {
        /* The controller halts after a NACK. Release the bus. */
        I2C(port, 0x58) = STOP;
        if (!finish(port)) return rc;
    }
    I2C(port, 4) |= 1 << 10;
    I2C(port, 0x80) = 1 | (9 << 1); /* nine clocks free a stuck target */
    I2C(port, 4) |= 1 << 11;
    delay(1);
    return rc;
}

static void begin(unsigned port, unsigned addr, const uint8_t *bytes, unsigned n)
{
    I2C(port, 0x18) |= 3 << 12;
    I2C(port, 0x18) &= ~(3u << 12);
    I2C(port, 0x1c) = addr << 1;
    for (unsigned i = 0; i < n; ++i) I2C(port, 0x1c) = bytes[i];
    I2C(port, 0x58) = RESTART;
    I2C(port, 0x5c) = WRITE | (n + 1);
}

int i2c_write(unsigned port, unsigned addr, const uint8_t *bytes, unsigned n)
{
    if (n > 31) return -EINVAL;
    begin(port, addr, bytes, n);
    I2C(port, 0x60) = STOP;
    return transfer(port);
}

int i2c_read(unsigned port, unsigned addr, const uint8_t *reg, unsigned nreg,
             uint8_t *out, unsigned n)
{
    if (!n || n > 32 || nreg > 30) return -EINVAL;
    begin(port, addr, reg, nreg);
    I2C(port, 0x1c) = (addr << 1) | 1;
    unsigned cmd = 0x60;
    I2C(port, cmd) = RESTART;
    I2C(port, cmd += 4) = WRITE | 1;
    if (n > 1) I2C(port, cmd += 4) = READ | (n - 1);
    I2C(port, cmd += 4) = READ | NACK | 1;
    I2C(port, cmd += 4) = STOP;
    int rc = transfer(port);
    if (!rc)
        for (unsigned i = 0; i < n; ++i) out[i] = I2C(port, 0x1c);
    return rc;
}
#endif
