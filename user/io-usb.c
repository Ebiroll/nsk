/*
 * io-usb: the USB server. As in QNX, the USB stack is a process of its own:
 * it owns one host controller (xHCI), finds the devices on its ports, and
 * gives USB drivers, which are other processes, their devices: control
 * transfers, bulk transfers, and streams. A driver reaches it through the
 * calls in usbdi.h (messages to the name /dev/io-usb<n>); devu-uvc is one.
 * The shell's "usb" lists what the servers have found.
 *
 *   runio io-usb <controller base> <n>      registers /dev/io-usb<n>
 *                                           (n + 256: say all the controller code says)
 *
 * init starts one per controller on the Raspberry Pi 5 (RP1 + 0x200000 and
 * + 0x300000). On the ROCK 5B start it by hand after U-Boot's "usb start",
 * e.g. runio io-usb 0xfc400000 0.
 *
 * A device belongs to one driver at a time: USB_OP_ATTACH by a second one
 * is refused, and everything but the list needs the device attached. When a
 * driver ends, however it ends, the kernel tells the server, which stops
 * the driver's streams and frees its devices.
 *
 * The controller code is devusb.c, the stand-alone test program, compiled
 * into this file with a server around it (IO_USB): one thread, one channel.
 * The loop takes the controller's interrupt, clients' messages and a 10 ms
 * tick from it. Control and single bulk transfers are done at once, the
 * server waiting for them (some ms); a message that arrives meanwhile is
 * put aside and served after. A stream is different: the server keeps the
 * endpoint's ring full of buffers, copies what arrives into a staging area,
 * and answers the driver's USB_OP_STREAM_READ with all of it, at the latest
 * when the next interrupt has been served. So a camera's 14000 payloads a
 * second cost 2000 messages, not 14000.
 *
 * Not yet: devices plugged in after the server started (it looks at the
 * ports once), isochronous endpoints, interrupt out endpoints, EHCI controllers.
 */
#ifdef __USAGE
%C - the USB server: owns one xHCI controller, serves USB drivers (started by init on the Pi 5)

runio %C <controller base> <n>      registers /dev/io-usb<n>; n + 256: with the controller code's full log
The shell's "usb" lists the devices; "usb camera" and "usb l515" start drivers.
#endif
#include <stdint.h>
#include <stdlib.h>
#include <nsk.h>
#include "iomsg.h"
#include "usbmsg.h"

union srv_msg {
    uint16_t        type;
    struct _pulse   pulse;
    struct { struct _io_usb h; uint8_t data[IO_USB_BULK_OUT_MAX]; } m;
};

/* The controller code says a lot, being a test program: here only when asked to. */
#include <stdio.h>
static int verbose;
#define printf(...) (verbose ? printf(__VA_ARGS__) : 0)
#define IO_USB 1
#define main devusb_main
#include "devusb.c"
#undef main
#undef printf
static int server_n;

/* ---- what the server knows of each device, by its index in devs[] ---- */
static struct known {
    int found;
    int owner;                          /* the attached driver's connection, or 0 */
    int owner_pid;
    struct usb_device_info info;
} known[MAX_SLOTS + 1];

static void server_found(struct dev *d, const uint8_t *dd)
{
    struct known *k = &known[d - devs];
    memset(k, 0, sizeof(*k));
    k->found = 1;
    k->info.dev = (int32_t)(d - devs);
    k->info.vendor = (uint16_t)(dd[8] | dd[9] << 8);
    k->info.product = (uint16_t)(dd[10] | dd[11] << 8);
    k->info.cls = dd[4];
    k->info.sub = dd[5];
    k->info.proto = dd[6];
    k->info.speed = (uint8_t)d->speed;
    k->info.port = (uint8_t)d->root_port;
    k->info.depth = d->parent_slot ? 1 : 0;
    uint8_t s[64];
    memset(s, 0, sizeof(s));
    if (dd[15] && !get_descriptor(d, 3, dd[15], 0x0409, s, sizeof(s)) && s[0] >= 4) {
        unsigned n = 0;
        for (unsigned i = 2; i + 1 < s[0] && n < sizeof(k->info.name) - 1; i += 2)
            k->info.name[n++] = s[i + 1] ? '?' : (char)s[i];
    }
    printf("io-usb%d: port %d%s: %04x:%04x %s (%s speed)\n", server_n, d->root_port, d->parent_slot ? ", behind a hub" : "",
           k->info.vendor, k->info.product, k->info.name, speed_name(d->speed));
}

/* ---- streams ---- */
#define SNBUF       48                  /* buffers on a stream's ring, CHUNK bytes each */
#define NSTREAM     4

static struct stream {
    struct dev *d;                      /* 0: free */
    unsigned dci;
    uint8_t ep;
    int running;
    int owner;
    uint8_t *sb;                        /* the buffers: cached DMA memory, kept for good */
    uint64_t sb_phys;
    int slot_buf[NTRB];                 /* which buffer the TRB at each ring position has */
    uint8_t *stage;                     /* arrived, not yet read: a head, then chunks */
    size_t staged;
    unsigned dropped;
    unsigned xfer;                      /* bytes asked for in one transfer: CHUNK, or an interrupt
                                           endpoint's packet size (a report is a transfer, also when
                                           it fills the packet) */
    int reader;                         /* rcvid of a waiting USB_OP_STREAM_READ, or 0 */
    uint64_t reader_since;
    int failed;
} streams[NSTREAM];

/* Few interrupts while a stream runs, prompt ones otherwise (see IMOD_STREAM). */
static void stream_pace(void)
{
    int running = 0;
    for (int i = 0; i < NSTREAM; i++)
        running |= streams[i].d && streams[i].running;
    if (irq_id >= 0)
        wr32(rt, IR0 + IMOD, running ? IMOD_STREAM : IMOD_FAST);
}

static struct stream *stream_of(struct dev *d, unsigned dci)
{
    for (int i = 0; i < NSTREAM; i++)
        if (streams[i].d == d && streams[i].dci == dci)
            return &streams[i];
    return 0;
}

static void stream_answer(struct stream *st)
{
    if (!st->reader)
        return;
    if (st->failed) {
        MsgError(st->reader, EIO);
    } else if (!st->running) {
        MsgReply(st->reader, 0, 0, 0);                          /* stopped */
    } else if (st->staged > sizeof(struct usb_stream_head)) {
        ((struct usb_stream_head *)(void *)st->stage)->dropped = st->dropped;
        MsgReply(st->reader, (long)st->staged, st->stage, st->staged);
        st->staged = sizeof(struct usb_stream_head);
    } else if (ClockTime() - st->reader_since > 1000000000ull) {
        ((struct usb_stream_head *)(void *)st->stage)->dropped = st->dropped;
        MsgReply(st->reader, (long)st->staged, st->stage, st->staged);     /* nothing for a second: say so */
    } else {
        return;                                                 /* nothing yet: the reader waits on */
    }
    st->reader = 0;
}

/* An event that no transfer in progress was waiting for. */
static void server_event(const struct event *e)
{
    if (((e->control >> 10) & 0x3f) != TRB_EV_TRANSFER)
        return;
    unsigned slot = e->control >> 24, dci = (e->control >> 16) & 0x1f;
    struct stream *st = 0;
    for (int i = 0; i < NSTREAM; i++)
        if (streams[i].d && streams[i].running && (unsigned)streams[i].d->slot == slot && streams[i].dci == dci)
            st = &streams[i];
    if (!st)
        return;
    struct ring *sr = &st->d->ring[dci];
    unsigned cc = e->status >> 24;
    unsigned at = (unsigned)((e->param - sr->phys) / sizeof(struct trb));
    if (at >= NTRB || (cc != 1 && cc != 13)) {
        printf("io-usb: stream on endpoint %02x: transfer error %u\n", st->ep, cc);
        st->failed = 1;
        return;
    }
    int b = st->slot_buf[at];
    const uint8_t *p = st->sb + (size_t)b * CHUNK;
    unsigned len = st->xfer - (e->status & 0xffffff);
    nsk_dma_sync(p, CHUNK);                                     /* forget what the cache held of this buffer */
    size_t need = sizeof(struct usb_chunk) + ((len + 3) & ~3u);
    if (st->staged + need > USB_STREAM_MAX) {
        st->dropped++;                                          /* the driver does not read fast enough */
    } else {
        struct usb_chunk c = { len, cc == 13 ? USB_CHUNK_SHORT : 0 };
        memcpy(st->stage + st->staged, &c, sizeof(c));
        memcpy(st->stage + st->staged + sizeof(c), p, len);
        st->staged += need;
    }
    nsk_dma_sync(p, CHUNK);                                     /* nothing of it in the cache while the device writes */
    st->slot_buf[sr->enq] = b;                                  /* the buffer goes back on the ring */
    ring_put(sr, st->sb_phys + (uint64_t)b * CHUNK, st->xfer, TRB_NORMAL << 10 | 1u << 2 | 1u << 5);
    wr32(dbell, st->d->slot * 4, dci);
}

static int stream_start(struct dev *d, uint8_t ep, int owner)
{
    unsigned dci = 2 * (ep & 15u) + 1;
    if (!(ep & 0x80) || !(d->eps & (1u << dci)))
        return -EINVAL;                                         /* a bulk in endpoint, opened */
    struct stream *st = stream_of(d, dci);
    for (int i = 0; i < NSTREAM && !st; i++)
        if (!streams[i].d)
            st = &streams[i];
    if (!st)
        return -ENOMEM;
    if (st->running)
        return -EBUSY;
    if (!st->sb) {
        st->sb = nsk_dma_alloc_cached((SNBUF + 1) * CHUNK, &st->sb_phys);
        st->stage = malloc(USB_STREAM_MAX);
        if ((void *)st->sb == MAP_FAILED || !st->stage) {
            st->sb = 0;
            return -ENOMEM;
        }
        st->sb_phys += bus_offset;
        size_t skip = (CHUNK - (st->sb_phys & (CHUNK - 1))) & (CHUNK - 1);   /* each buffer inside one 32 KiB block */
        st->sb += skip;
        st->sb_phys += skip;
    }
    st->d = d;
    st->dci = dci;
    st->ep = ep;
    st->owner = owner;
    st->staged = sizeof(struct usb_stream_head);
    st->dropped = 0;
    st->failed = 0;
    st->reader = 0;
    st->xfer = d->int_mps[dci] && d->int_mps[dci] < CHUNK ? d->int_mps[dci] : CHUNK;
    memset(st->sb, 0, SNBUF * CHUNK);
    nsk_dma_sync(st->sb, SNBUF * CHUNK);
    struct ring *sr = &d->ring[dci];
    for (int i = 0; i < SNBUF; i++) {
        st->slot_buf[sr->enq] = i;
        ring_put(sr, st->sb_phys + (uint64_t)i * CHUNK, st->xfer, TRB_NORMAL << 10 | 1u << 2 | 1u << 5);
    }
    st->running = 1;
    stream_pace();
    wr32(dbell, d->slot * 4, dci);
    return 0;
}

/* Stop the endpoint in the controller, then tell the device: for a bulk
 * stream CLEAR_FEATURE(halt) is how it is stopped. The ring keeps what was
 * queued; USB_OP_OPEN_PIPE starts it afresh. */
static void stream_stop(struct stream *st)
{
    if (!st->running)
        return;
    st->running = 0;
    stream_pace();
    command(0, 0, 15u << 10 | st->dci << 16 | (uint32_t)st->d->slot << 24, 0);   /* Stop Endpoint */
    if (!st->d->int_mps[st->dci])                               /* an interrupt endpoint is only left alone */
        control(st->d, 0x02, 1, 0, st->ep, 0, 0);
    stream_answer(st);
}

/* ---- clients ---- */
/* A ring, and only what was received of a message is copied: one may be 64 KiB. */
#define NDEFERRED 8
static struct { int rcvid; struct _msg_info info; union srv_msg msg; } deferred[NDEFERRED];
static int ndeferred, deferred_first;

static size_t msg_bytes(const struct _msg_info *info)
{
    return info->msglen > 0 && (size_t)info->msglen < sizeof(union srv_msg) ? (size_t)info->msglen : sizeof(union srv_msg);
}
static int gone[16], ngone;

static void server_defer(int rcvid)
{
    if (ndeferred == NDEFERRED) {
        MsgError(rcvid, EAGAIN);
        return;
    }
    const int at = (deferred_first + ndeferred) % NDEFERRED;
    deferred[at].rcvid = rcvid;
    deferred[at].info = srv_info;
    memcpy(&deferred[at].msg, &srv_msg, msg_bytes(&srv_info));
    ndeferred++;
}

static void server_gone(int coid)
{
    if (ngone < (int)(sizeof(gone) / sizeof(gone[0])))
        gone[ngone++] = coid;
}

static void release(int coid)
{
    for (int i = 0; i < NSTREAM; i++)
        if (streams[i].d && streams[i].owner == coid) {
            streams[i].reader = 0;                              /* its reader is gone with it */
            stream_stop(&streams[i]);
        }
    for (int i = 1; i <= MAX_SLOTS; i++)
        if (known[i].owner == coid)
            known[i].owner = known[i].owner_pid = 0;
}

static void serve(int rcvid, const struct _msg_info *info, union srv_msg *msg)
{
    static uint8_t data[IO_USB_DATA_MAX];
    struct _io_usb *m = &msg->m.h;
    if (msg->type == _IO_CONNECT) {                             /* an open of the name: nothing to keep */
        MsgReply(rcvid, 0, 0, 0);
        return;
    }
    if (msg->type != _IO_USB || info->msglen < (int)sizeof(*m)) {
        MsgError(rcvid, ENOSYS);
        return;
    }
    if (m->op == USB_OP_LIST) {
        static struct usb_device_info list[MAX_SLOTS];
        int n = 0;
        for (int i = 1; i <= MAX_SLOTS; i++)
            if (known[i].found) {
                list[n] = known[i].info;
                list[n++].owner_pid = known[i].owner_pid;
            }
        MsgReply(rcvid, n, list, (size_t)n * sizeof(list[0]));
        return;
    }
    if (m->dev < 1 || m->dev > MAX_SLOTS || !known[m->dev].found) {
        MsgError(rcvid, ENODEV);
        return;
    }
    struct known *k = &known[m->dev];
    struct dev *d = &devs[m->dev];
    if (m->op == USB_OP_ATTACH) {
        if (k->owner && k->owner != info->coid) {
            MsgError(rcvid, EBUSY);                             /* one driver at a time */
            return;
        }
        k->owner = info->coid;
        k->owner_pid = info->pid;
        MsgReply(rcvid, 0, 0, 0);
        return;
    }
    if (k->owner != info->coid) {
        MsgError(rcvid, EPERM);                                 /* attach it first */
        return;
    }
    unsigned dci = 2 * (m->ep & 15u) + (m->ep >> 7);
    struct stream *st = stream_of(d, dci);
    long r;
    switch (m->op) {
    case USB_OP_DETACH:
        release(info->coid);
        MsgReply(rcvid, 0, 0, 0);
        return;
    case USB_OP_CONTROL: {
        int in = m->rt & 0x80;
        if (m->len > IO_USB_DATA_MAX || (!in && info->msglen < (int)(sizeof(*m) + m->len))) {
            MsgError(rcvid, EINVAL);
            return;
        }
        if (!in)
            memcpy(data, msg->m.data, m->len);
        r = control(d, m->rt, m->req, m->value, m->index, (uint16_t)m->len, m->len ? data : 0);
        if (r >= 0 && m->rt == 0x00 && m->req == 9)
            d->reconfigured = ~0u;                              /* SET_CONFIGURATION: see add_endpoint */
        if (r)
            MsgError(rcvid, EIO);
        else
            MsgReply(rcvid, 0, data, in ? m->len : 0);
        return;
    }
    case USB_OP_OPEN_PIPE:
        if (!(m->ep & 15) || (st && st->running)) {
            MsgError(rcvid, EINVAL);
            return;
        }
        r = add_endpoint(d, m->ep, m->arg, m->arg2 ? m->arg2 : 1, m->value);    /* value: an interrupt endpoint's interval */
        break;
    case USB_OP_BULK: {
        /* The transfer's buffer is cached DMA memory (uncached memory is
         * some ten times slower to copy from), 64 KiB that do not cross a
         * 64 KiB boundary, as a TRB wants. The kernel takes no DMA memory
         * as a message's data, hence the copy for the reply. */
        static uint8_t *buf, copy[IO_USB_BULK_IN_MAX];
        static uint64_t buf_phys;
        if (!buf) {
            uint64_t p;
            uint8_t *v = nsk_dma_alloc_cached(2 * IO_USB_BULK_IN_MAX, &p);
            if ((void *)v != MAP_FAILED) {
                size_t skip = (size_t)(-p & (IO_USB_BULK_IN_MAX - 1));
                buf = v + skip;
                buf_phys = p + skip + bus_offset;
            }
        }
        int in = m->ep & 0x80;
        if (!buf || m->len > (in ? IO_USB_BULK_IN_MAX : IO_USB_BULK_OUT_MAX) || !(d->eps & (1u << dci)) || (st && st->running) ||
            (!in && info->msglen < (int)(sizeof(*m) + m->len))) {
            MsgError(rcvid, EINVAL);
            return;
        }
        if (!in)
            memcpy(buf, msg->m.data, m->len);
        nsk_dma_sync(buf, m->len);                              /* out: into memory; in: nothing of it in the cache */
        r = bulk(d, m->ep, buf_phys, m->len, m->arg ? (int)m->arg : 1000, 0);
        if (r < 0) {
            MsgError(rcvid, (int)-r);
        } else if (in) {
            nsk_dma_sync(buf, (size_t)r);                       /* forget what the cache may have read meanwhile */
            memcpy(copy, buf, (size_t)r);
            MsgReply(rcvid, r, copy, (size_t)r);
        } else {
            MsgReply(rcvid, r, 0, 0);
        }
        return;
    }
    case USB_OP_STREAM_START:
        r = stream_start(d, m->ep, info->coid);
        break;
    case USB_OP_STREAM_READ:
        if (!st || !st->d || st->reader) {
            MsgError(rcvid, EINVAL);
            return;
        }
        st->reader = rcvid;
        st->reader_since = ClockTime();
        stream_answer(st);                                      /* at once if there is data, else later */
        return;
    case USB_OP_STREAM_STOP:
        if (st)
            stream_stop(st);
        r = 0;
        break;
    default:
        r = -ENOSYS;
    }
    if (r < 0)
        MsgError(rcvid, (int)-r);
    else
        MsgReply(rcvid, r, 0, 0);
}

int main(void)
{
    uint64_t base = (uint64_t)__nsk_arg[0];
    int n = (int)__nsk_arg[1] & 0xff;
    verbose = (int)__nsk_arg[1] >> 8 & 1;
    server_n = n;
    char name[24];
    snprintf(name, sizeof(name), "/dev/io-usb%d", n);
    pthread_setname_np(0, "io-usb");
    if (!base || n < 0 || n > 9) {
        printf("io-usb: usage: runio io-usb <controller base> <n>\n");
        return 1;
    }
    if ((irq_chid = events_channel()) < 0 || xhci_start(base))
        return 1;
    xhci_ports();
    if (nsk_path_attach(name, irq_chid) < 0) {
        printf("io-usb: cannot register %s (is one running already?)\n", name);
        wr32(op, USBCMD, rd32(op, USBCMD) & ~CMD_RUN);
        return 1;
    }
    int count = 0;
    for (int i = 1; i <= MAX_SLOTS; i++)
        count += known[i].found;
    if (verbose)
        printf("io-usb: %s ready, %d device(s)\n", name, count);

    for (;;) {
        while (ndeferred) {                                     /* oldest first */
            static union srv_msg msg;
            int rcvid = deferred[deferred_first].rcvid;
            struct _msg_info info = deferred[deferred_first].info;
            memcpy(&msg, &deferred[deferred_first].msg, msg_bytes(&info));
            deferred_first = (deferred_first + 1) % NDEFERRED;
            ndeferred--;
            serve(rcvid, &info, &msg);
        }
        while (ngone)
            release(gone[--ngone]);
        struct event e;
        while (event_get(&e))
            server_event(&e);
        for (int i = 0; i < NSTREAM; i++)
            if (streams[i].d)
                stream_answer(&streams[i]);
        if (!ndeferred && !ngone)
            events_wait(0);
    }
}
