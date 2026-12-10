/*
 * devc-serusb: the driver for USB serial devices of the CDC ACM class (a
 * u-blox GPS receiver, most modems, microcontroller boards), named after
 * QNX's and used the same way: it registers /dev/serusb1, and a program
 * opens that, sets the speed with tcsetattr() and reads.
 *
 * A USB driver as in QNX: a process of its own without I/O privilege, which
 * asks io-usb for its device (usbdi.h). Two threads: one takes what the
 * device sends from io-usb and puts it into a ring; the other serves the
 * name: _IO_READ, _IO_WRITE, the termios devctls and _IO_NOTIFY (select()).
 *
 * The port is always raw: a read returns what has arrived, at least one
 * byte, and waits for that. There is no echo, no line editing and no flow
 * control. Speed and format (c_cflag) go to the device as SET_LINE_CODING;
 * a device that is not really a serial line (a GPS receiver's USB port)
 * accepts and ignores them.
 *
 * Not for adapters with a protocol of their own (FTDI, CP210x, PL2303,
 * CH340), and a device plugged in after io-usb started is not seen.
 */
#ifdef __USAGE
%C - USB serial driver (CDC ACM: GPS receivers, modems): serves /dev/serusb<n>

run %C [n [quiet]]    the n-th such device (default 1) as /dev/serusb<n>
Needs io-usb, the USB server (start usb). The shell's "start serusb" does the same.
Then: cat /dev/serusb1, or gps.
#endif
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <nsk.h>
#include <pthread.h>
#include <termios.h>
#include <sys/stat.h>
#include "iomsg.h"
#include "usbdi.h"

#define PULSE_RX        1
#define PULSE_GONE      2
#define RING            16384

static int usb, dev, self_coid;
static unsigned comm_if, ep_in, ep_out, mps_in, mps_out;
static struct usb_device_info info;

static pthread_mutex_t lock;
static uint8_t ring[RING];
static unsigned ring_at, ring_count;
static unsigned long received, lost, sent;

static unsigned le16(const uint8_t *p) { return p[0] | p[1] << 8; }

/* Is this a CDC ACM device? Where its endpoints are, if so. */
static int look(void)
{
    static uint8_t cfg[IO_USB_DATA_MAX];
    unsigned total, cls = 0xff, ifn = 0, data_if = 0xff;

    if (usbd_control(usb, dev, 0x80, 6, 2 << 8, 0, cfg, 9) < 0 || (total = le16(cfg + 2)) > sizeof(cfg) ||
        usbd_control(usb, dev, 0x80, 6, 2 << 8, 0, cfg, (uint16_t)total) < 0)
        return -1;
    comm_if = ep_in = ep_out = 0;
    for (unsigned at = 9; at + 2 <= total; at += cfg[at]) {
        const uint8_t *p = cfg + at;
        if (p[0] < 2 || at + p[0] > total)
            break;
        if (p[1] == 4 && p[0] >= 9) {                           /* an interface */
            ifn = p[2];
            cls = p[5];
            if (cls == 0x02 && p[6] == 0x02)                    /* communications, abstract control model */
                comm_if = ifn;
        } else if (p[1] == 5 && p[0] >= 7 && cls == 0x0a && (p[3] & 3) == 2 &&     /* CDC data, bulk */
                   (data_if == 0xff || data_if == ifn)) {
            data_if = ifn;
            if (p[2] & 0x80) {
                ep_in = p[2];
                mps_in = le16(p + 4) & 0x7ff;
            } else {
                ep_out = p[2];
                mps_out = le16(p + 4) & 0x7ff;
            }
        }
    }
    return ep_in && ep_out ? 0 : -1;
}

/* Find the n-th CDC ACM device on any controller and make it ours.
 * 0, or -1: none; -2: no USB server. */
static int find(int nth, int *controller_out)
{
    int servers = 0, seen = 0;
    for (int c = 0; c < USBD_CONTROLLERS; c++) {
        if ((usb = usbd_connect(c)) < 0)
            continue;
        servers++;
        struct usb_device_info list[16];
        int n = usbd_list(usb, list, 16);
        for (int i = 0; i < n; i++) {
            if (list[i].cls != 0x02 && list[i].cls != 0xef && list[i].cls != 0x00)
                continue;                                       /* (ef, 00: the class is per interface) */
            if (list[i].cls == 0x02 && list[i].owner_pid) {
                seen++;                                         /* another devc-serusb has this one */
                continue;
            }
            dev = list[i].dev;
            if (usbd_attach(usb, dev) < 0)
                continue;
            if (look() == 0 && ++seen == nth) {
                info = list[i];
                *controller_out = c;
                return 0;
            }
            usbd_detach(usb, dev);
        }
        usbd_disconnect(usb);
    }
    return servers ? -1 : -2;
}

/* Speed and format to the device. */
static int line_coding(const struct termios *t)
{
    unsigned speed = t->c_ospeed > 0 ? (unsigned)t->c_ospeed : 9600;
    unsigned size = t->c_cflag & CSIZE;
    uint8_t lc[7] = { (uint8_t)speed, (uint8_t)(speed >> 8), (uint8_t)(speed >> 16), (uint8_t)(speed >> 24),
                      t->c_cflag & CSTOPB ? 2 : 0,
                      !(t->c_cflag & PARENB) ? 0 : t->c_cflag & PARODD ? 1 : 2,
                      size == CS5 ? 5 : size == CS6 ? 6 : size == CS7 ? 7 : 8 };
    return usbd_control(usb, dev, 0x21, 0x20, 0, (uint16_t)comm_if, lc, sizeof(lc));
}

/* What the device sends, from io-usb into the ring. */
static void *receiver(void *arg)
{
    static uint8_t in[USB_STREAM_MAX];
    (void)arg;
    pthread_setname_np(0, "serusb-rx");
    for (;;) {
        long n = usbd_stream_read(usb, dev, (uint8_t)ep_in, in, sizeof(in));
        if (n < (long)sizeof(struct usb_stream_head))
            break;                                              /* unplugged, or the server is gone */
        unsigned got = 0;
        pthread_mutex_lock(&lock);
        for (size_t at = sizeof(struct usb_stream_head); at + sizeof(struct usb_chunk) <= (size_t)n; ) {
            struct usb_chunk c;
            memcpy(&c, in + at, sizeof(c));
            const uint8_t *p = in + at + sizeof(c);
            at += sizeof(c) + ((c.len + 3) & ~3u);
            if (at > (size_t)n)
                break;
            for (unsigned i = 0; i < c.len; i++) {
                if (ring_count == RING) {                       /* nobody reads: the oldest goes */
                    ring_at = (ring_at + 1) % RING;
                    ring_count--;
                    lost++;
                }
                ring[(ring_at + ring_count++) % RING] = p[i];
            }
            got += c.len;
        }
        received += got;
        pthread_mutex_unlock(&lock);
        if (got)
            MsgSendPulse(self_coid, 21, PULSE_RX, 0);
    }
    MsgSendPulse(self_coid, 21, PULSE_GONE, 0);
    return 0;
}

/* Answer a read with what there is. The bytes leave the ring only when the
 * reply reached the reader: it may have given up (a timeout). 1: answered
 * or gone, 0: nothing to give yet. */
static int answer_read(int rcvid, uint32_t want)
{
    static uint8_t out[4096];
    pthread_mutex_lock(&lock);
    unsigned n = ring_count < want ? ring_count : want;
    if (n > sizeof(out))
        n = sizeof(out);
    for (unsigned i = 0; i < n; i++)
        out[i] = ring[(ring_at + i) % RING];
    pthread_mutex_unlock(&lock);
    if (!n && want)
        return 0;
    if (MsgReply(rcvid, n, out, n) == 0) {
        pthread_mutex_lock(&lock);
        ring_at = (ring_at + n) % RING;                         /* (the receiver only adds, or drops the oldest
                                                                   when full: then some of these go twice) */
        ring_count -= n < ring_count ? n : ring_count;
        pthread_mutex_unlock(&lock);
    }
    return 1;
}

int main(void)
{
    int unit = __nsk_arg[0] > 0 ? (int)__nsk_arg[0] : 1, quiet = __nsk_arg[1] == 1;
    int controller = 0, r = -2;
    char name[24];

    pthread_setname_np(0, "devc-serusb");
    /* At boot the USB servers have only just been started: give them time. */
    for (int tries = 0; tries < 30 && (r = find(unit, &controller)) < 0; tries++)
        usleep(200000);
    if (r < 0) {
        if (!quiet)
            printf(r == -2 ? "devc-serusb: no USB server (io-usb) is running: start usb\n" :
                   "devc-serusb: no USB serial device (CDC ACM) number %d found (usb lists the devices)\n", unit);
        return 1;
    }
    struct termios tio;
    memset(&tio, 0, sizeof(tio));
    tio.c_cflag = CS8 | CREAD | CLOCAL;
    tio.c_cc[VMIN] = 1;
    tio.c_ispeed = tio.c_ospeed = B9600;

    int e1 = usbd_control(usb, dev, 0x00, 9, 1, 0, 0, 0);       /* SET_CONFIGURATION 1 */
    int e2 = line_coding(&tio);
    int e3 = usbd_control(usb, dev, 0x21, 0x22, 3, (uint16_t)comm_if, 0, 0);   /* DTR and RTS on */
    int e4 = usbd_open_pipe(usb, dev, (uint8_t)ep_in, mps_in, 1);
    int e5 = usbd_open_pipe(usb, dev, (uint8_t)ep_out, mps_out, 1);
    int e6 = e4 < 0 ? e4 : usbd_stream_start(usb, dev, (uint8_t)ep_in);
    if (e1 < 0 || e4 < 0 || e5 < 0 || e6 < 0) {
        printf("devc-serusb: cannot set up %04x:%04x (configuration %d, endpoints %d %d, stream %d)\n",
               info.vendor, info.product, e1, e4, e5, e6);
        return 1;
    }
    int chid = ChannelCreate(0);
    self_coid = ConnectAttach(0, 0, chid, 0, 0);
    snprintf(name, sizeof(name), "/dev/serusb%d", unit);
    if (chid < 0 || self_coid < 0 || nsk_path_attach(name, chid) < 0) {
        printf("devc-serusb: cannot register %s\n", name);
        return 2;
    }
    pthread_t th;
    if (pthread_create(&th, 0, receiver, 0))
        return 2;
    printf("devc-serusb: %s is %04x:%04x %s, controller %d (in %02x, out %02x%s)\n", name, info.vendor,
           info.product, info.name, controller, ep_in, ep_out,
           e2 < 0 || e3 < 0 ? "; it takes no line settings" : "");

    static union {
        uint16_t            type;
        struct _pulse       pulse;
        struct _io_write    wr;
        struct _io_read     rd;
        struct _io_notify   nt;
        struct { struct _io_devctl dc; union { struct termios t; int i; } d; } ctl;
        char                raw[sizeof(struct _io_write) + IO_WRITE_MAX];
    } msg;
    int reader = 0, watcher = 0, gone = 0;
    uint32_t reader_want = 0;
    struct _msg_info mi;

    for (;;) {
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), &mi);

        if (rcvid < 0)
            return 3;
        if (rcvid == 0) {
            if (msg.pulse.code == PULSE_GONE) {
                gone = 1;
                printf("devc-serusb: %s: the device is gone\n", name);
                if (reader)
                    MsgError(reader, EIO);
                if (watcher)
                    MsgReply(watcher, _NOTIFY_COND_INPUT, 0, 0);    /* its read will say */
                return 1;                                       /* and with us the name */
            }
            if (reader && answer_read(reader, reader_want))
                reader = 0;
            if (watcher && ring_count) {
                MsgReply(watcher, _NOTIFY_COND_INPUT, 0, 0);
                watcher = 0;
            }
        } else if (gone) {
            MsgError(rcvid, EIO);
        } else if (msg.type == _IO_READ) {
            if (!answer_read(rcvid, msg.rd.nbytes)) {
                if (reader)
                    MsgError(reader, EINTR);                    /* (a reader that gave up gets nothing: ESRCH) */
                reader = rcvid;
                reader_want = msg.rd.nbytes;
            }
        } else if (msg.type == _IO_WRITE && msg.wr.nbytes <= IO_WRITE_MAX) {
            long n = msg.wr.nbytes ? usbd_bulk(usb, dev, (uint8_t)ep_out, msg.raw + sizeof(msg.wr),
                                               msg.wr.nbytes, 1000) : 0;
            if (n < 0) {
                MsgError(rcvid, (int)-n);
            } else {
                sent += (unsigned long)n;
                MsgReply(rcvid, n, 0, 0);
            }
        } else if (msg.type == _IO_NOTIFY) {
            if (ring_count || msg.nt.nowait || !(msg.nt.flags & _NOTIFY_COND_INPUT)) {
                MsgReply(rcvid, ring_count ? _NOTIFY_COND_INPUT : 0, 0, 0);
            } else {
                if (watcher)
                    MsgError(watcher, EINTR);
                watcher = rcvid;
            }
        } else if (msg.type == _IO_DEVCTL) {
            unsigned got = mi.msglen > (int)sizeof(msg.ctl.dc) ? (unsigned)mi.msglen - sizeof(msg.ctl.dc) : 0;
            unsigned out = 0;
            int e = EOK;
            if (msg.ctl.dc.dcmd == DCMD_CHR_TCGETATTR) {
                msg.ctl.d.t = tio;
                out = sizeof(tio);
            } else if (msg.ctl.dc.dcmd == DCMD_CHR_TCSETATTR && got >= sizeof(tio)) {
                tio = msg.ctl.d.t;
                if (!tio.c_ospeed)
                    tio.c_ospeed = tio.c_ispeed;
                line_coding(&tio);                              /* (refused by some: nothing to do about it) */
            } else if (msg.ctl.dc.dcmd == DCMD_CHR_TCFLUSH && got >= sizeof(int)) {
                if (msg.ctl.d.i != TCOFLUSH) {
                    pthread_mutex_lock(&lock);
                    ring_count = 0;
                    pthread_mutex_unlock(&lock);
                }
            } else {
                e = ENOSYS;
            }
            if (e) {
                MsgError(rcvid, e);
            } else {
                struct _io_devctl_reply *rep = (void *)&msg.ctl.dc;
                *rep = (struct _io_devctl_reply){ 0, 0, out, 0 };
                MsgReply(rcvid, 0, &msg, sizeof(*rep) + out);
            }
        } else if (msg.type == _IO_STAT) {
            struct _io_stat_reply st = { S_IFCHR | 0666, 0, 0 };
            MsgReply(rcvid, 0, &st, sizeof(st));
        } else if (msg.type == _IO_CONNECT || msg.type == _IO_CLOSE) {
            MsgReply(rcvid, 0, 0, 0);
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }
}
