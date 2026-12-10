/*
 * The i2c-master library, after QNX's: the part of an I2C driver that is
 * the same for every controller. It has main(): it asks the hardware
 * driver linked with it for its functions (i2c_master_getfuncs), starts it,
 * registers /dev/i2c<unit> and serves the clients' devctl()s, read()s and
 * write()s by calling those functions. One transaction at a time: the
 * library has one thread, so a SENDRECV is never interleaved with another.
 *
 * NSK programs have two numbers for arguments, not a command line:
 *   runio i2c-<chip> <controller base> <unit>
 * The driver's init() gets them as argv[1] and argv[2], in text.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <nsk.h>
#include "iomsg.h"
#include <hw/i2c.h>

#define NOCB 32
static struct { int coid; i2c_addr_t slave; } ocb[NOCB];       /* per open: the address it set */

static i2c_addr_t *ocb_of(int coid, int make)
{
    int free_one = -1;
    for (int i = 0; i < NOCB; i++) {
        if (ocb[i].coid == coid)
            return &ocb[i].slave;
        if (!ocb[i].coid && free_one < 0)
            free_one = i;
    }
    if (!make || free_one < 0)
        return 0;
    ocb[free_one].coid = coid;
    ocb[free_one].slave = (i2c_addr_t){ 0, I2C_ADDRFMT_7BIT };
    return &ocb[free_one].slave;
}

static int status_errno(i2c_status_t s)
{
    if (s & I2C_STATUS_DONE)
        return EOK;
    return s & I2C_STATUS_NACK ? ENXIO : s & I2C_STATUS_ARBL ? EAGAIN : s & I2C_STATUS_BUSY ? EBUSY : EIO;
}

static i2c_master_funcs_t f;
static void *hdl;

/* address, then bytes out, then bytes in; a repeated start between the two */
static int transact(const i2c_addr_t *slave, void *out, unsigned out_len, void *in, unsigned in_len, unsigned stop)
{
    if (f.set_slave_addr(hdl, slave->addr, (i2c_addrfmt_t)slave->fmt) < 0)
        return EINVAL;
    int e = EOK;
    if (out_len)
        e = status_errno(f.send(hdl, out, out_len, in_len ? 0 : stop));
    if (!e && in_len)
        e = status_errno(f.recv(hdl, in, in_len, stop));
    return e;
}

int main(void)
{
    static char a1[24], a2[12], name[16] = "i2c-master";
    static char *argv[] = { name, a1, a2, 0 };
    static struct {
        union {
            uint16_t type;
            struct _io_devctl dc;
            struct _io_read rd;
            struct _io_write wr;
        } h;
        uint8_t data[IO_DEVCTL_MAX];
    } msg;
    _Static_assert(sizeof(msg.h) == sizeof(struct _io_devctl_reply), "the reply header goes where the request's was");
    int unit = (int)__nsk_arg[1];
    snprintf(a1, sizeof(a1), "0x%lx", (unsigned long)__nsk_arg[0]);
    snprintf(a2, sizeof(a2), "%d", unit);

    f.size = sizeof(f);
    if (i2c_master_getfuncs(&f, sizeof(f)) < 0 || !f.init || !f.send || !f.recv || !f.set_slave_addr) {
        printf("i2c-master: the driver's function table is incomplete\n");
        return 1;
    }
    if (!(hdl = f.init(3, argv)))
        return 1;
    char path[24];
    snprintf(path, sizeof(path), "/dev/i2c%d", unit);
    int chid = ChannelCreate(0);
    if (chid < 0 || nsk_path_attach(path, chid) < 0) {
        printf("i2c-master: cannot register %s (is the driver running already?)\n", path);
        if (f.fini)
            f.fini(hdl);
        return 1;
    }

    for (;;) {
        struct _msg_info info;
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), &info);
        if (rcvid == 0) {
            struct _pulse *p = (void *)&msg;
            if (p->code == _PULSE_CODE_DISCONNECT)
                for (int i = 0; i < NOCB; i++)
                    if (ocb[i].coid == p->value.sival_int)
                        ocb[i].coid = 0;
            continue;
        }
        if (rcvid < 0)
            continue;
        i2c_addr_t *mine = ocb_of(info.coid, 1);
        int e = EOK;
        unsigned out = 0;                                       /* data bytes in the reply */
        if (msg.h.type == _IO_CONNECT) {
            MsgReply(rcvid, 0, 0, 0);
            continue;
        } else if (msg.h.type == _IO_CLOSE) {
            for (int i = 0; i < NOCB; i++)
                if (ocb[i].coid == info.coid)
                    ocb[i].coid = 0;
            MsgReply(rcvid, 0, 0, 0);
            continue;
        } else if (!mine) {
            e = ENFILE;
        } else if (msg.h.type == _IO_WRITE) {                   /* write(): to the address set with the devctl */
            unsigned n = msg.h.wr.nbytes;
            e = n > IO_DEVCTL_MAX || info.msglen < (int)(sizeof(msg.h) + n) ? EINVAL :
                transact(mine, msg.data, n, 0, 0, 1);
            if (e)
                MsgError(rcvid, e);
            else
                MsgReply(rcvid, n, 0, 0);
            continue;
        } else if (msg.h.type == _IO_READ) {
            unsigned n = msg.h.rd.nbytes > IO_DEVCTL_MAX ? IO_DEVCTL_MAX : msg.h.rd.nbytes;
            e = transact(mine, 0, 0, msg.data, n, 1);
            if (e)
                MsgError(rcvid, e);
            else
                MsgReply(rcvid, n, msg.data, n);
            continue;
        } else if (msg.h.type != _IO_DEVCTL) {
            e = ENOSYS;
        } else {
            unsigned n = msg.h.dc.nbytes, got = info.msglen > (int)sizeof(msg.h) ? (unsigned)info.msglen - sizeof(msg.h) : 0;
            void *d = msg.data;
            switch (msg.h.dc.dcmd) {
            case DCMD_I2C_SET_SLAVE_ADDR: {
                i2c_addr_t *a = d;
                if (got < sizeof(*a) || (a->fmt != I2C_ADDRFMT_7BIT && a->fmt != I2C_ADDRFMT_10BIT))
                    e = EINVAL;
                else
                    *mine = *a;
                break;
            }
            case DCMD_I2C_SET_BUS_SPEED: {
                unsigned speed = 0;
                e = got < 4 || !f.set_bus_speed || f.set_bus_speed(hdl, *(uint32_t *)d, &speed) < 0 ? EINVAL : EOK;
                break;
            }
            case DCMD_I2C_MASTER_SEND: {
                i2c_masterhdr_t *m = d;
                e = got < sizeof(*m) || got < sizeof(*m) + m->len ? EINVAL :
                    transact(mine, m + 1, m->len, 0, 0, m->stop);
                break;
            }
            case DCMD_I2C_MASTER_RECV: {
                i2c_masterhdr_t *m = d;
                if (got < sizeof(*m) || n < sizeof(*m) + m->len)
                    e = EINVAL;
                else if (!(e = transact(mine, 0, 0, m + 1, m->len, m->stop)))
                    out = sizeof(*m) + m->len;
                break;
            }
            case DCMD_I2C_SEND: {
                i2c_send_t *m = d;
                e = got < sizeof(*m) || got < sizeof(*m) + m->len ? EINVAL :
                    transact(&m->slave, m + 1, m->len, 0, 0, m->stop);
                break;
            }
            case DCMD_I2C_RECV: {
                i2c_recv_t *m = d;
                if (got < sizeof(*m) || n < sizeof(*m) + m->len)
                    e = EINVAL;
                else if (!(e = transact(&m->slave, 0, 0, m + 1, m->len, m->stop)))
                    out = sizeof(*m) + m->len;
                break;
            }
            case DCMD_I2C_SENDRECV: {                           /* the bytes read replace the bytes sent */
                i2c_sendrecv_t *m = d;
                if (got < sizeof(*m) || got < sizeof(*m) + m->send_len || n < sizeof(*m) + m->recv_len)
                    e = EINVAL;
                else if (!(e = transact(&m->slave, m + 1, m->send_len, m + 1, m->recv_len, m->stop)))
                    out = sizeof(*m) + m->recv_len;
                break;
            }
            case DCMD_I2C_DRIVER_INFO:
                if (n < sizeof(i2c_driver_info_t) || !f.driver_info || f.driver_info(hdl, d) < 0)
                    e = EINVAL;
                else
                    out = sizeof(i2c_driver_info_t);
                break;
            case DCMD_I2C_BUS_RESET:
                e = f.bus_reset && f.bus_reset(hdl) == 0 ? EOK : EIO;
                break;
            default:
                e = ENOSYS;                                     /* QNX: ENOTTY */
            }
        }
        if (e) {
            MsgError(rcvid, e);
        } else {
            struct _io_devctl_reply *r = (void *)&msg.h;
            *r = (struct _io_devctl_reply){ 0, 0, out, 0 };
            MsgReply(rcvid, 0, &msg, sizeof(*r) + out);
        }
    }
}
