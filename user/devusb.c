/*
 * devusb: a USB host driver for an xHCI controller (the ROCK 5B's DWC3 in
 * host mode), first stage: bring the controller up, find the devices on its
 * ports, through hubs, and print what they are. Later stages (UVC video for
 * the RealSense L515) build on the same slot, ring and control-transfer code.
 *
 * Like the PCIe Ethernet, this relies on U-Boot: "usb start" has switched
 * the DWC3 to host mode and brought up its PHYs. The driver resets the xHCI
 * part and runs it from its interrupt (see events_wait); a controller whose
 * interrupt it does not know, and the EHCI code, are polled.
 *
 *   runio /proc/boot/devusb [base]       base 0 = 0xfcd00000, the ROCK 5B's USB 3 host (xHCI)
 *   runio /proc/boot/devusb [base] 1     an EHCI controller (USB 2): base 0 = 0xfc800000
 *   runio /proc/boot/devusb [base] 2     xHCI, and take depth frames from a RealSense L515 found there
 *   runio /proc/boot/devusb [base] 5     xHCI, and serve the pictures of a UVC camera that streams over
 *                                        a bulk endpoint (YUY2 640 x 480, TCP port 5151: tools/uvcview.py)
 *   runio /proc/boot/devusb [base] 6     EHCI, and the same for a camera with a bulk stream that sits in a
 *                                        USB 2 socket (8 bit grey or YUY2)
 *
 * Raspberry Pi 5: the two xHCI controllers (DWC3, left in host mode by the
 * firmware) are in RP1, behind PCIe, at RP1 + 0x200000 and RP1 + 0x300000,
 * each with one USB 3 and one USB 2 Type-A port:
 *
 *   runio /proc/boot/devusb 0x1c00200000 [2|3]    (0x1f00200000 under QEMU)
 *
 * A base above 64 GB is taken to be in RP1: the driver then switches on the
 * ports' power (VBUS_EN on GPIO42, over-current on GPIO43, as the QNX BSP's
 * "gpio-rp1 set 42 a2 pn; gpio-rp1 set 43 a2 pu"), and gives the controller
 * bus addresses: RAM as RP1 sees it, through the PCIe controller's inbound
 * window (the firmware leaves it at 0, Linux would use 0x10_0000_0000).
 *
 * The board's USB 2 ports (and the hub behind its blue Type-A ports) are on the
 * EHCI controllers. Only high-speed devices: low and full speed ones would need
 * the companion OHCI or split transactions through the hub.
 *
 * Written from the xHCI 1.1 specification's register and TRB layouts.
 */
#ifdef __USAGE
%C - USB host driver (xHCI, EHCI): lists devices; RealSense L515 depth

runio %C [base]          xHCI: list what is plugged in
runio %C [base] 1        an EHCI controller (USB 2)
runio %C [base] 2        xHCI: one L515 depth frame to /sd/l515.z16
runio %C [base] 3        xHCI: L515 depth on TCP port 5150 (tools/l515view.py)
runio %C [base] 4        EHCI: a UVC webcam on TCP port 5151 (tools/uvcview.py)
runio %C [base] 5        xHCI: a UVC camera with a bulk stream, on TCP port 5151
runio %C [base] 6        EHCI: a UVC camera, bulk or isochronous stream (8 bit grey or YUY2), on TCP port 5151
Bases: ROCK 5B xHCI 0xfc400000 (default 0xfcd00000), EHCI 0xfc800000;
       Raspberry Pi 4 xHCI 0x600000000 (the VL805 behind PCIe; the bridge is set up first)
       Raspberry Pi 5 xHCI 0x1c00200000 and 0x1c00300000 (in RP1)
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "rp1.h"

#define DEFAULT_BASE    0xfcd00000UL
#define EHCI_BASE       0xfc800000UL

/* Raspberry Pi 5: RP1 and the PCIe controller it hangs on */
#define RP1_MIN         0x1000000000UL  /* a base above this is in RP1 */
#define RP1_SIZE        0x400000UL      /* RP1's BAR1: its peripherals */
#define RP1_IO_BANK2    0x0d8000        /* GPIO 34..53 */
#define RP1_PADS_BANK2  0x0f8000
#define PCIE2_BASE      0x1000120000UL
#define RC_BAR2_CONFIG  0x4034          /* the inbound window for RAM: PCI base and size code */
static uint64_t bus_offset;             /* added to every address the controller is given */

/* Raspberry Pi 4: the USB ports are on a VIA VL805 xHCI controller behind
 * the BCM2711's PCIe bridge. The bridge is ours to bring up (pi4_pcie_setup):
 * the controller's registers then sit at PI4_XHCI, and RAM is at bus
 * address PI4_BUS_OFFSET + its physical address, as in Linux's device tree. */
#define PI4_XHCI        0x600000000UL   /* the CPU side of the bridge's window to PCI memory */
#define PI4_PCIE        0xfd500000UL
#define PI4_PCI_MEM     0xf8000000UL    /* the PCI side of that window: where the VL805's BAR goes */
#define PI4_WIN_SIZE    0x04000000UL
#define PI4_BUS_OFFSET  0x400000000UL
#define PI4_XHCI_IRQ    (32 + 143)      /* the bridge's INTA */

/* ---- registers ---- */
#define CAPLENGTH       0x00            /* u8 */
#define HCSPARAMS1      0x04
#define HCSPARAMS2      0x08
#define HCCPARAMS1      0x10
#define DBOFF           0x14
#define RTSOFF          0x18

#define USBCMD          0x00
#define  CMD_RUN        (1u << 0)
#define  CMD_RESET      (1u << 1)
#define USBSTS          0x04
#define  STS_HALTED     (1u << 0)
#define  STS_NOTREADY   (1u << 11)
#define CRCR            0x18
#define DCBAAP          0x30
#define CONFIG          0x38
#define PORTSC(i)       (0x400 + 0x10 * (i))
#define  PS_CCS         (1u << 0)
#define  PS_PED         (1u << 1)
#define  PS_PR          (1u << 4)
#define PS_WPR      (1u << 31)
#define  PS_PP          (1u << 9)
#define  PS_SPEED(v)    (((v) >> 10) & 0xf)
#define  PS_CHANGES     0x00fe0000u     /* CSC PEC WRC OCC PRC PLC CEC: write 1 to clear */
#define  PS_KEEP        ((1u << 9) | (3u << 14) | (7u << 25))   /* PP, PIC, wake enables */
#define  PS_PRC         (1u << 21)
#define  PS_PLS(v)      (((v) >> 5) & 0xf)

#define  CMD_INTE       (1u << 2)       /* interrupts from the interrupters */
#define  STS_EINT       (1u << 3)       /* an interrupter has something: write 1 to clear */
#define IR0             0x20            /* interrupter 0, from the runtime registers */
#define  IMAN           0x00            /* bit 0: pending (write 1 to clear), bit 1: enable */
#define  IMOD           0x04            /* least time between interrupts, in units of 250 ns */
#define  ERSTSZ         0x08
#define  ERSTBA         0x10
#define  ERDP           0x18

/* TRB types */
#define TRB_NORMAL      1
#define TRB_SETUP       2
#define TRB_DATA        3
#define TRB_STATUS      4
#define TRB_LINK        6
#define TRB_ENABLE_SLOT 9
#define TRB_ADDRESS     11
#define TRB_CONFIGURE   12
#define TRB_EVALUATE    13
#define TRB_RESET_EP    14
#define TRB_SET_DEQ     16
#define TRB_EV_TRANSFER 32
#define TRB_EV_COMMAND  33
#define TRB_EV_PORT     34

#define NTRB            64              /* per ring, the last is the link */
#define MAX_SLOTS       16

struct trb { uint64_t param; uint32_t status, control; };

struct ring {
    volatile struct trb *trb;
    uint64_t phys;
    unsigned enq, cycle;
};

struct dev {
    int slot;                           /* 0: unused */
    int speed;                          /* xHCI speed ID: 1 FS, 2 LS, 3 HS, 4 SS */
    uint32_t route;
    int root_port;
    int is_hub, hub_ports;
    int parent_slot, parent_port;
    uint16_t mps0;
    struct ring ep0;
    struct ring ring[32];               /* the other endpoints' transfer rings, by context index */
    volatile uint8_t *out;              /* device context (output) */
    uint64_t out_phys;
    uint32_t eps;                       /* xHCI: endpoints configured, a bit per context index */
    uint16_t int_mps[32];               /* an interrupt endpoint's packet size, by context index; 0: bulk */
    uint32_t reconfigured;              /* endpoints, by context index, whose sequence number the device has set
                                           back since they were configured: SET_CONFIGURATION does that to all */
    int addr;                           /* EHCI: the USB address */
    volatile uint32_t *qh;              /* EHCI: its endpoint 0 queue head */
    uint64_t qh_phys;
};

static int ehci_mode;
static int control(struct dev *d, uint8_t rt_, uint8_t req, uint16_t value, uint16_t index,
                   uint16_t len, void *buf);
static int address_device(struct dev *d);

static volatile uint8_t *cap, *op, *rt, *dbell;
static unsigned csz;                    /* context size: 32 or 64 bytes */
static unsigned max_ports, max_slots;

/* a bump allocator over one chunk of DMA memory */
static uint8_t *pool;
static uint64_t pool_phys;
static size_t pool_used, pool_size;

static void *dma(size_t len, size_t align, uint64_t *phys)
{
    size_t at = (pool_used + align - 1) & ~(align - 1);
    if (at + len > pool_size) {
        printf("devusb: out of DMA memory\n");
        return 0;
    }
    pool_used = at + len;
    memset(pool + at, 0, len);
    if (phys)
        *phys = pool_phys + at;
    return pool + at;
}

static inline uint32_t rd32(volatile uint8_t *base, unsigned off) { return *(volatile uint32_t *)(base + off); }
static inline void wr32(volatile uint8_t *base, unsigned off, uint32_t v) { *(volatile uint32_t *)(base + off) = v; }
static inline void wr64(volatile uint8_t *base, unsigned off, uint64_t v)
{
    wr32(base, off, (uint32_t)v);
    wr32(base, off + 4, (uint32_t)(v >> 32));
}

static struct ring cmd_ring, ev_ring;
static unsigned ev_deq, ev_cycle = 1;
static uint64_t *dcbaa;
static uint64_t dcbaa_phys;
static struct dev devs[MAX_SLOTS + 1];
static uint8_t *dbuf;                   /* a page for descriptors and the like */
static uint64_t dbuf_phys;

static int ring_init(struct ring *r)
{
    r->trb = dma(NTRB * sizeof(struct trb), 64, &r->phys);
    if (!r->trb)
        return -ENOMEM;
    r->enq = 0;
    r->cycle = 1;
    r->trb[NTRB - 1].param = r->phys;                    /* link back to the start, toggling the cycle */
    r->trb[NTRB - 1].control = TRB_LINK << 10 | 1u << 1 | 0;
    return 0;
}

/* put one TRB on a ring; returns its physical address */
static uint64_t ring_put(struct ring *r, uint64_t param, uint32_t status, uint32_t control)
{
    volatile struct trb *t = &r->trb[r->enq];
    uint64_t at = r->phys + r->enq * sizeof(struct trb);
    t->param = param;
    t->status = status;
    __asm__ volatile("dmb sy" ::: "memory");
    t->control = control | r->cycle;
    if (++r->enq == NTRB - 1) {
        r->trb[NTRB - 1].control = TRB_LINK << 10 | 1u << 1 | r->cycle;
        r->enq = 0;
        r->cycle ^= 1;
    }
    return at;
}

struct event { uint64_t param; uint32_t status, control; };

/* the next event, or 0 */
static int event_get(struct event *e)
{
    volatile struct trb *t = &ev_ring.trb[ev_deq];
    if ((t->control & 1) != ev_cycle)
        return 0;
    __asm__ volatile("dmb sy" ::: "memory");
    e->param = t->param;
    e->status = t->status;
    e->control = t->control;
    if (++ev_deq == NTRB) {
        ev_deq = 0;
        ev_cycle ^= 1;
    }
    wr64(rt, IR0 + ERDP, ev_ring.phys + ev_deq * sizeof(struct trb) | 8);   /* EHB: clear busy */
    return 1;
}

/* ---- waiting for events: the interrupt, or polling ----
 *
 * With an interrupt (xhci_irq_setup), the driver sleeps in MsgReceive until
 * the controller says that the event ring has something, and uses no
 * processor while nothing happens; before, it read the ring in a loop and
 * kept one core busy. The order is the usual one: clear "event interrupt"
 * and the interrupter's "pending", let RP1 send its next message, and only
 * then read the ring until it is empty. An event that arrives after the
 * last look raises the interrupt again, so none is slept through. A ticker
 * wakes the loop every 10 ms all the same: for the timeouts, and so that a
 * lost interrupt costs a pause and not the stream.
 *
 * The interrupter is moderated (IMOD): at most one interrupt in 500 us, so
 * a camera's thousands of payloads a second come a handful at a time. */
#define PULSE_IRQ       1
#define PULSE_TICK      2
#ifdef IO_USB                           /* io-usb.c: this file with a server around it */
static union srv_msg srv_msg;
static struct _msg_info srv_info;
static void server_defer(int rcvid);
static void server_gone(int scoid);
static void server_event(const struct event *e);
struct dev;
static void server_found(struct dev *d, const uint8_t *dd);
#endif
static int irq_chid = -1, irq_coid, irq_num, irq_id, irq_rp1_line = -1;
static unsigned long irq_count, tick_wakes;

static void *irq_ticker(void *arg)
{
    (void)arg;
    for (;;) {
        usleep(10000);
        MsgSendPulse(irq_coid, 10, PULSE_TICK, 0);
    }
    return 0;
}

/* Sleep until the controller may have events (or 10 ms have gone). Without
 * an interrupt: returns at once after a short sleep if `nap`, else at once. */
static void events_wait(int nap)
{
    if (irq_chid < 0) {
        if (nap)
            usleep(100);
        return;
    }
#ifdef IO_USB
    /* The server's one channel carries its clients' messages too. One that
     * arrives while a transfer is being waited for is put aside
     * (server_defer) and answered when the server is back in its loop. */
    int rcvid = MsgReceive(irq_chid, &srv_msg, sizeof(srv_msg), &srv_info);
    if (rcvid != 0) {
        if (rcvid > 0)
            server_defer(rcvid);
        return;
    }
    struct _pulse p = srv_msg.pulse;
    if (p.code == _PULSE_CODE_DISCONNECT) {
        server_gone(p.value.sival_int);
        return;
    }
#else
    struct _pulse p;
    if (MsgReceive(irq_chid, &p, sizeof(p), 0) != 0)
        return;
#endif
    if (p.code == PULSE_IRQ) {
        irq_count++;
        wr32(op, USBSTS, STS_EINT);
        wr32(rt, IR0 + IMAN, rd32(rt, IR0 + IMAN) | 3);         /* pending off, still enabled */
        /* "Event handler busy" was set with the interrupt, and only a write
         * of the dequeue pointer clears it. event_get() does that for each
         * event, but the ring may be empty already (a wake-up by the ticker
         * read it): then nothing would clear it, and no interrupt would
         * come again until the ticker's next round. */
        wr64(rt, IR0 + ERDP, ev_ring.phys + ev_deq * sizeof(struct trb) | 8);
        if (irq_rp1_line >= 0)
            rp1_irq_ack((unsigned)irq_rp1_line);                /* RP1 may report the line again */
        InterruptUnmask(irq_num, irq_id);
    } else {
        tick_wakes++;
    }
}

/* The channel that events_wait sleeps on, and its ticker. */
static int events_channel(void)
{
    int chid = ChannelCreate(0);
    pthread_t t;
    irq_coid = ConnectAttach(0, 0, chid, 0, 0);
    if (chid < 0 || irq_coid < 0 || pthread_create(&t, 0, irq_ticker, 0))
        return -1;
    return chid;
}

/* Interrupt moderation, in units of 250 ns between interrupts. A stream of
 * camera payloads (14000 a second) wants few interrupts, each for many
 * transfers; a disk's command, data and status each wait for one, so there
 * any pause is lost time (0.5 ms a phase: a 64 KiB read took 6 ms). */
#define IMOD_STREAM     2000            /* 500 us */
#define IMOD_FAST       40              /* 10 us */

/* Turn the controller's interrupt on. irq: the GIC interrupt number, or 0
 * with rp1_line >= 0 for a controller in RP1 (MSI-X: an edge). On failure
 * the driver polls as before. Called when the controller runs. */
static void xhci_irq_setup(int irq, int rp1_line)
{
    unsigned flags = 0;
    if (rp1_line >= 0) {
        irq = rp1_irq_enable((unsigned)rp1_line);
        flags = NSK_INTR_FLAGS_EDGE;
        if (irq < 0) {
            printf("devusb: no RP1 interrupt (step %d): polling\n", -irq);
            return;
        }
    }
    if (irq <= 0)
        return;
    int chid = irq_chid >= 0 ? irq_chid : events_channel();     /* the server has made it already */
    struct sigevent ev;
    if (chid < 0)
        return;
    SIGEV_PULSE_INIT(&ev, irq_coid, 21, PULSE_IRQ, 0);
    irq_id = InterruptAttachEvent(irq, &ev, flags);
    if (irq_id < 0) {
        printf("devusb: cannot attach interrupt %d (%d): polling\n", irq, irq_id);
        return;
    }
    irq_num = irq;
    irq_rp1_line = rp1_line;
    irq_chid = chid;
#ifdef IO_USB
    wr32(rt, IR0 + IMOD, IMOD_FAST);                            /* the server slows it while a stream runs */
#else
    wr32(rt, IR0 + IMOD, IMOD_STREAM);
#endif
    wr32(rt, IR0 + IMAN, 3);                                    /* enabled, nothing pending */
    wr32(op, USBCMD, rd32(op, USBCMD) | CMD_INTE);
    printf("devusb: interrupt %d%s\n", irq, rp1_line >= 0 ? " (RP1, MSI-X)" : "");
}

/* Before the controller is stopped at the end: no more interrupts from it. */
static void xhci_irq_off(void)
{
    if (irq_chid < 0)
        return;
    wr32(op, USBCMD, rd32(op, USBCMD) & ~CMD_INTE);
    wr32(rt, IR0 + IMAN, 1);
    printf("devusb: %lu interrupts, %lu wake-ups by the ticker\n", irq_count, tick_wakes);
}

/* wait for the event of a given type (command completion or transfer)
 * for the TRB at `trb_phys`; other events are dropped. Returns the
 * completion code, or -1 on a timeout. */
static struct event last_event;         /* the one wait_event returned for */

static int wait_event(unsigned type, uint64_t trb_phys, int ms, int *slot_out)
{
    uint64_t end = ClockTime() + (uint64_t)ms * 1000000ull;
    for (;;) {
        struct event e;
        while (event_get(&e)) {
            unsigned t = (e.control >> 10) & 0x3f;
            unsigned cc = e.status >> 24;
            if (t == type && type == TRB_EV_TRANSFER && e.param != trb_phys && cc != 1 && cc != 13) {
                last_event = e;                 /* an earlier TRB of the same transfer failed (a stall) */
                return (int)cc;
            }
            if (t == type && e.param == trb_phys) {
                last_event = e;
                if (slot_out)
                    *slot_out = (int)(e.control >> 24);
                return (int)(e.status >> 24);
            }
#ifdef IO_USB
            server_event(&e);                   /* not ours: a stream's, perhaps */
#endif
        }
        if (ClockTime() >= end)
            return -1;
        events_wait(1);
    }
}

static int command(uint64_t param, uint32_t status, uint32_t control, int *slot_out)
{
    uint64_t at = ring_put(&cmd_ring, param, status, control);
    wr32(dbell, 0, 0);
    int code = wait_event(TRB_EV_COMMAND, at, 1000, slot_out);
    if (code < 0)                               /* seen now and then on the first run: what does the controller say? */
        printf("devusb: no answer to command %u: USBSTS %08x, CRCR %08x, event ring at %u, next there %08x\n",
               (control >> 10) & 0x3f, rd32(op, 0x04), rd32(op, 0x18), ev_deq,
               (unsigned)ev_ring.trb[ev_deq].control);
    return code;
}

/* After an error an endpoint is halted with our TRBs still on its ring:
 * reset it and move its dequeue pointer to where we will write next. */
static void ep_restart(struct dev *d, unsigned dci, struct ring *r)
{
    command(0, 0, TRB_RESET_EP << 10 | dci << 16 | (uint32_t)d->slot << 24, 0);
    command((r->phys + r->enq * sizeof(struct trb)) | r->cycle, 0,
            TRB_SET_DEQ << 10 | dci << 16 | (uint32_t)d->slot << 24, 0);
}

/* ---- control transfers on endpoint 0 ---- */

static int xhci_control(struct dev *d, uint8_t rt_, uint8_t req, uint16_t value, uint16_t index,
                        uint16_t len, void *buf)
{
    int in = rt_ & 0x80;
    uint64_t setup = (uint64_t)rt_ | (uint64_t)req << 8 | (uint64_t)value << 16 |
                     (uint64_t)index << 32 | (uint64_t)len << 48;
    uint32_t trt = len ? (in ? 3 : 2) : 0;
    if (!in && len)
        memcpy(dbuf, buf, len);
    ring_put(&d->ep0, setup, 8, TRB_SETUP << 10 | 1u << 6 | trt << 16);
    if (len)
        ring_put(&d->ep0, dbuf_phys, len, TRB_DATA << 10 | (in ? 1u << 16 : 0));
    uint64_t last = ring_put(&d->ep0, 0, 0, TRB_STATUS << 10 | 1u << 5 | ((len && in) ? 0 : 1u << 16));
    wr32(dbell, d->slot * 4, 1);
    int code = wait_event(TRB_EV_TRANSFER, last, 2000, 0);
    if (code != 1 && code != 13) {
        ep_restart(d, 1, &d->ep0);              /* a stall halts the endpoint: start it again */
        return -EIO - (code < 0 ? 0 : code);
    }
    if (in && len)
        memcpy(buf, dbuf, len);
    return 0;
}

static int get_descriptor(struct dev *d, uint8_t type, uint8_t index, uint16_t langid, void *buf, uint16_t len)
{
    return control(d, 0x80, 6, (uint16_t)(type << 8 | index), langid, len, buf);
}

/* ---- contexts ---- */

static volatile uint32_t *ctx(volatile uint8_t *base, unsigned i) { return (volatile uint32_t *)(base + i * csz); }

static void ep0_context(volatile uint32_t *c, struct dev *d)
{
    c[0] = 0;
    c[1] = 3u << 1 | 4u << 3 | (uint32_t)d->mps0 << 16;       /* CErr 3, control endpoint */
    uint64_t deq = d->ep0.phys | 1;                            /* dequeue cycle state 1 */
    c[2] = (uint32_t)deq;
    c[3] = (uint32_t)(deq >> 32);
    c[4] = 8;
}

static void slot_context(volatile uint32_t *c, struct dev *d, unsigned entries)
{
    c[0] = d->route | (uint32_t)d->speed << 20 | (d->is_hub ? 1u << 26 : 0) | entries << 27;
    c[1] = (uint32_t)d->root_port << 16 | (d->is_hub ? (uint32_t)d->hub_ports << 24 : 0);
    c[2] = (uint32_t)d->parent_slot | (uint32_t)d->parent_port << 8;
}

static int configure_hub(struct dev *d)
{
    uint64_t in_phys;
    volatile uint8_t *in = dma(33 * 64, 64, &in_phys);
    if (!in)
        return -ENOMEM;
    ctx(in, 0)[1] = 1;                                         /* add: the slot context only */
    slot_context(ctx(in, 1), d, 1);
    return command(in_phys, 0, TRB_CONFIGURE << 10 | (uint32_t)d->slot << 24, 0) == 1 ? 0 : -EIO;
}

static int xhci_address_device(struct dev *d)
{
    int code, slot = 0;
    code = command(0, 0, TRB_ENABLE_SLOT << 10, &slot);
    if (code != 1 || slot <= 0 || slot > MAX_SLOTS) {
        printf("devusb: no slot (code %d)\n", code);
        return -EIO;
    }
    d->slot = slot;
    if (ring_init(&d->ep0))
        return -ENOMEM;
    d->mps0 = d->speed == 4 ? 512 : d->speed == 3 ? 64 : 8;
    d->out = dma(csz * 32, 64, &d->out_phys);
    uint64_t in_phys;
    volatile uint8_t *in = dma(csz * 33, 64, &in_phys);
    if (!d->out || !in)
        return -ENOMEM;
    dcbaa[slot] = d->out_phys;
    ctx(in, 0)[1] = 3;                                         /* add the slot and endpoint 0 */
    slot_context(ctx(in, 1), d, 1);
    ep0_context(ctx(in, 2), d);
    code = command(in_phys, 0, TRB_ADDRESS << 10 | (uint32_t)slot << 24, 0);
    if (code != 1) {
        printf("devusb: address device failed (code %d)\n", code);
        return -EIO;
    }
    return 0;
}

/* After the first 8 bytes of the device descriptor: the real packet size of
 * endpoint 0 (low and full speed are guessed as 8). Evaluate Context only
 * looks at that field of the endpoint context. */
static int fix_mps0(struct dev *d, unsigned mps)
{
    if (mps == d->mps0)
        return 0;
    d->mps0 = (uint16_t)mps;
    uint64_t in_phys;
    volatile uint8_t *in = dma(csz * 33, 64, &in_phys);
    if (!in)
        return -ENOMEM;
    ctx(in, 0)[1] = 2;                                         /* endpoint 0 only */
    ep0_context(ctx(in, 2), d);
    return command(in_phys, 0, TRB_EVALUATE << 10 | (uint32_t)d->slot << 24, 0) == 1 ? 0 : -EIO;
}

/* ---- descriptors, printed ---- */

static void print_string(struct dev *d, uint8_t index, const char *label)
{
    uint8_t s[64];
    if (!index)
        return;
    memset(s, 0, sizeof(s));
    if (get_descriptor(d, 3, index, 0x0409, s, sizeof(s)) || s[0] < 4)
        return;
    char text[32];
    unsigned n = 0;
    for (unsigned i = 2; i + 1 < s[0] && n < sizeof(text) - 1; i += 2)
        text[n++] = s[i + 1] ? '?' : (char)s[i];
    text[n] = 0;
    printf(" %s \"%s\"", label, text);
}

static const char *speed_name(int s)
{
    return s == 1 ? "full" : s == 2 ? "low" : s == 3 ? "high" : s == 4 ? "super" : s == 5 ? "super+" : "?";
}

static void enumerate(int speed, uint32_t route, int root_port, int parent_slot, int parent_port, int depth);
__attribute__((unused)) static void dump_config(struct dev *d, int speed);
static void l515_capture(struct dev *d);
static void ep_restart(struct dev *d, unsigned dci, struct ring *r);
static int capture;                     /* arg1 == 2: take frames from an L515; 3: and serve them */
static int stream;                      /* arg1 == 3: frames to a TCP client, until stopped */
static int webcam;                      /* EHCI, and serve a UVC camera's pictures: 1 isochronous (arg1 4), 2 bulk (6) */
static void uvc_iso_capture(struct dev *d);
static void uvc_bulk_capture(struct dev *d);
static void uvc_ehci_bulk_capture(struct dev *d);
static int bulkcam;                     /* arg1 == 5: xHCI, and serve a UVC camera that streams over bulk */

static void walk_hub(struct dev *hub, int depth)
{
    uint8_t d[16];
    uint16_t type = hub->speed >= 4 ? 0x2a : 0x29;
    const uint16_t len = hub->speed >= 4 ? 12 : 9;
    memset(d, 0, sizeof(d));
    /* The hub descriptor is a class request (0xa0). Some hubs also answer the
     * standard one (0x80); the Pi 4's VIA hub does not. */
    if ((control(hub, 0xa0, 6, (uint16_t)(type << 8), 0, len, d) || d[2] == 0) &&
        (get_descriptor(hub, (uint8_t)type, 0, 0, d, len) || d[2] == 0)) {
        printf("devusb: hub descriptor unreadable\n");
        return;
    }
    hub->is_hub = 1;
    hub->hub_ports = d[2] > 15 ? 15 : d[2];
    uint8_t cfg[16];
    if (get_descriptor(hub, 2, 0, 0, cfg, 9) == 0)
        control(hub, 0x00, 9, cfg[5], 0, 0, 0);                /* SET_CONFIGURATION */
    if (!ehci_mode)
        configure_hub(hub);
    for (int p = 1; p <= hub->hub_ports; p++)
        control(hub, 0x23, 3, 8, (uint16_t)p, 0, 0);           /* SET_FEATURE PORT_POWER */
    usleep(300000);
    for (int p = 1; p <= hub->hub_ports; p++) {
        uint8_t st[4];
        if (control(hub, 0xa3, 0, 0, (uint16_t)p, 4, st))
            continue;
        if (!(st[0] & 1))
            continue;                                          /* nothing connected */
        control(hub, 0x23, 3, 4, (uint16_t)p, 0, 0);           /* SET_FEATURE PORT_RESET */
        for (int i = 0; i < 100; i++) {
            usleep(10000);
            control(hub, 0xa3, 0, 0, (uint16_t)p, 4, st);
            if (st[2] & 0x10)
                break;                                         /* C_PORT_RESET */
        }
        control(hub, 0x23, 1, 20, (uint16_t)p, 0, 0);          /* CLEAR_FEATURE C_PORT_RESET */
        control(hub, 0xa3, 0, 0, (uint16_t)p, 4, st);
        if (!(st[0] & 2))
            continue;                                          /* not enabled */
        int speed = hub->speed >= 4 ? 4 : (st[1] & 4) ? 3 : (st[1] & 2) ? 2 : 1;
        if (ehci_mode && speed != 3) {
            printf("devusb: hub port %d: a %s speed device, not supported by this driver yet\n", p, speed_name(speed));
            continue;
        }
        enumerate(speed, hub->route | (uint32_t)p << (4 * (unsigned)depth), hub->root_port, hub->slot, p, depth + 1);
    }
}

static void enumerate(int speed, uint32_t route, int root_port, int parent_slot, int parent_port, int depth)
{
    static int ndev;
    if (depth > 5 || ndev >= MAX_SLOTS)
        return;
    struct dev *d = 0;
    for (int i = 1; i <= MAX_SLOTS; i++)
        if (!devs[i].slot && !devs[i].mps0) { d = &devs[i]; break; }
    if (!d)
        return;
    ndev++;
    memset(d, 0, sizeof(*d));
    d->speed = speed;
    d->route = route;
    d->root_port = root_port;
    d->parent_slot = parent_slot;
    d->parent_port = parent_port;
    if (address_device(d))
        return;
    uint8_t dd[18];
    memset(dd, 0, sizeof(dd));
    if (get_descriptor(d, 1, 0, 0, dd, 8)) {
        printf("devusb: no answer to GET_DESCRIPTOR\n");
        return;
    }
    if (!ehci_mode)
        fix_mps0(d, dd[7] >= 9 && speed >= 4 ? 1u << dd[7] : dd[7]);
    if (get_descriptor(d, 1, 0, 0, dd, 18)) {
        printf("devusb: device descriptor unreadable\n");
        return;
    }
    for (int i = 0; i < depth; i++)
        printf("  ");
    printf("slot %d port %d %s speed: %04x:%04x class %02x/%02x/%02x, USB %x.%02x",
           d->slot, root_port, speed_name(speed), dd[8] | dd[9] << 8, dd[10] | dd[11] << 8,
           dd[4], dd[5], dd[6], dd[3], dd[2]);
    print_string(d, dd[14], "by");
    print_string(d, dd[15], "product");
    print_string(d, dd[16], "serial");
    printf("\n");
#ifdef IO_USB
    server_found(d, dd);
    if (dd[4] == 9)
        walk_hub(d, depth);
#else
    if (dd[4] == 9)
        walk_hub(d, depth);
    else
        dump_config(d, speed);
#endif
    if (capture && (dd[8] | dd[9] << 8) == 0x8086 && (dd[10] | dd[11] << 8) == 0x0b64)
        l515_capture(d);
    if (webcam == 1)
        uvc_iso_capture(d);
    if (webcam == 2 && dd[4] == 0xef && dd[5] == 2)             /* bulk, or isochronous when it has no bulk stream */
        uvc_ehci_bulk_capture(d);
    else if (webcam == 2 && dd[4] != 9)
        uvc_iso_capture(d);
    if (bulkcam && dd[4] == 0xef && dd[5] == 2)                 /* a composite device: is it a camera? */
        uvc_bulk_capture(d);
}

/* ---- the configuration descriptor, in words ---- */

static unsigned le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static unsigned le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }

static void print_guid(const uint8_t *g)
{
    int text = 1;                               /* a format GUID starts with its four-character code */
    for (int i = 0; i < 4; i++)
        if (g[i] < 0x20 || g[i] > 0x7e)
            text = 0;
    if (text)
        printf("'%c%c%c%c' ", g[0], g[1], g[2], g[3]);
    printf("%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", le32(g), le16(g + 4), le16(g + 6),
           g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

/* A class-specific interface descriptor of a video (UVC) interface. */
static void video_descriptor(const uint8_t *p, unsigned len, int subclass)
{
    unsigned st = p[2];
    if (subclass == 1) {                        /* VideoControl */
        if (st == 1 && len >= 12) {
            printf("      VC header: UVC %x.%02x, %u bytes of control descriptors, %u streaming interface(s):",
                   p[4], p[3], le16(p + 5), p[11]);
            for (unsigned i = 0; i < p[11] && 12 + i < len; i++)
                printf(" %u", p[12 + i]);
            printf("\n");
        } else if (st == 2 && len >= 8) {
            printf("      input terminal %u: type %04x", p[3], le16(p + 4));
            if (le16(p + 4) == 0x0201 && len >= 15) {
                printf(" (camera), controls");
                for (unsigned i = 0; i < p[14] && 15 + i < len; i++)
                    printf(" %02x", p[15 + i]);
            }
            printf("\n");
        } else if (st == 3 && len >= 9) {
            printf("      output terminal %u: type %04x, source %u\n", p[3], le16(p + 4), p[7]);
        } else if (st == 4 && len >= 5) {
            printf("      selector unit %u: %u inputs\n", p[3], p[4]);
        } else if (st == 5 && len >= 8) {
            printf("      processing unit %u: source %u, controls", p[3], p[4]);
            for (unsigned i = 0; i < p[7] && 8 + i < len; i++)
                printf(" %02x", p[8 + i]);
            printf("\n");
        } else if (st == 6 && len >= 24) {
            unsigned pins = p[21];
            printf("      extension unit %u: ", p[3]);
            print_guid(p + 4);
            printf(", %u controls, source", p[20]);
            for (unsigned i = 0; i < pins && 22 + i < len; i++)
                printf(" %u", p[22 + i]);
            if (22 + pins < len) {
                unsigned n = p[22 + pins];
                printf(", bitmap");
                for (unsigned i = 0; i < n && 23 + pins + i < len; i++)
                    printf(" %02x", p[23 + pins + i]);
            }
            printf("\n");
        } else {
            printf("      VC descriptor subtype %u, %u bytes\n", st, len);
        }
        return;
    }
    if (st == 1 && len >= 13) {                 /* VideoStreaming */
        printf("      VS input header: %u format(s), %u bytes, endpoint %02x, terminal %u\n",
               p[3], le16(p + 4), p[6], p[8]);
    } else if ((st == 4 || st == 0x10) && len >= 27) {
        printf("      format %u (%s): ", p[3], st == 4 ? "uncompressed" : "frame based");
        print_guid(p + 5);
        printf(", %u bits per pixel, %u frame size(s)\n", p[21], p[4]);
    } else if (st == 6 && len >= 11) {
        printf("      format %u (MJPEG): %u frame size(s)\n", p[3], p[4]);
    } else if ((st == 5 || st == 7) && len >= 26) {
        unsigned n = p[25];
        printf("        frame %u: %u x %u", p[3], le16(p + 5), le16(p + 7));
        if (n) {
            printf(", fps");
            for (unsigned i = 0; i < n && 26 + 4 * i + 3 < len; i++) {
                unsigned iv = le32(p + 26 + 4 * i);
                printf(" %u", iv ? 10000000 / iv : 0);
            }
        } else if (len >= 38) {
            printf(", fps %u to %u", le32(p + 30) ? 10000000 / le32(p + 30) : 0,
                   le32(p + 26) ? 10000000 / le32(p + 26) : 0);
        }
        printf("\n");
    } else if (st == 0x11 && len >= 26) {
        unsigned n = p[21];
        printf("        frame %u: %u x %u, fps", p[3], le16(p + 5), le16(p + 7));
        for (unsigned i = 0; i < n && 26 + 4 * i + 3 < len; i++) {
            unsigned iv = le32(p + 26 + 4 * i);
            printf(" %u", iv ? 10000000 / iv : 0);
        }
        printf("\n");
    } else if (st == 0x0d) {
        ;                                       /* colour matching: not interesting here */
    } else {
        printf("      VS descriptor subtype %u, %u bytes\n", st, len);
    }
}

static void dump_config(struct dev *d, int speed)
{
    static const char *const kinds[] = { "control", "isochronous", "bulk", "interrupt" };
    static uint8_t cfg[4096];
    if (get_descriptor(d, 2, 0, 0, cfg, 9)) {
        printf("  no configuration descriptor\n");
        return;
    }
    unsigned total = le16(cfg + 2);
    if (total > sizeof(cfg)) {
        printf("  configuration descriptor of %u bytes: only the first %u read\n", total, (unsigned)sizeof(cfg));
        total = sizeof(cfg);
    }
    if (get_descriptor(d, 2, 0, 0, cfg, (uint16_t)total)) {
        printf("  configuration descriptor (%u bytes) unreadable\n", total);
        return;
    }
    printf("  configuration %u: %u interface(s), %u bytes, %u mA\n", cfg[5], cfg[4], total,
           cfg[8] * (speed >= 4 ? 8u : 2u));
    int cls = 0, sub = 0;
    for (unsigned at = 9; at + 2 <= total; ) {
        const uint8_t *p = cfg + at;
        unsigned len = p[0], type = p[1];
        if (len < 2 || at + len > total)
            break;
        if (type == 0x0b && len >= 8) {
            printf("  function: interfaces %u to %u, class %02x/%02x/%02x", p[2], p[2] + p[3] - 1, p[4], p[5], p[6]);
            print_string(d, p[7], "");
            printf("\n");
        } else if (type == 4 && len >= 9) {
            cls = p[5];
            sub = p[6];
            printf("    interface %u alt %u: class %02x/%02x/%02x, %u endpoint(s)", p[2], p[3], p[5], p[6], p[7], p[4]);
            print_string(d, p[8], "");
            printf("\n");
        } else if (type == 5 && len >= 7) {
            printf("      endpoint %02x: %s %s, max packet %u", p[2], kinds[p[3] & 3], (p[2] & 0x80) ? "in" : "out",
                   le16(p + 4) & 0x7ff);
            if ((le16(p + 4) >> 11) & 3)
                printf(" x%u", ((le16(p + 4) >> 11) & 3) + 1);
            if ((p[3] & 3) != 2)
                printf(", interval %u", p[6]);
            printf("\n");
        } else if (type == 0x30 && len >= 6) {
            printf("        SuperSpeed: burst %u, attributes %02x, %u bytes per interval\n", p[2] + 1, p[3], le16(p + 4));
        } else if (type == 0x24 && cls == 0x0e && len >= 3) {
            video_descriptor(p, len, sub);
        } else if (type == 0x21 && cls == 3 && len >= 9) {
            printf("      HID %x.%02x, report descriptor of %u bytes\n", p[3], p[2], le16(p + 7));
        } else if (type == 0x25) {
            ;                                   /* class-specific endpoint */
        } else {
            printf("      descriptor type %02x, %u bytes\n", type, len);
        }
        at += len;
    }
}

/* ---- bulk endpoints, and depth frames from a RealSense L515 ---- */

/* Add a bulk endpoint to the device's configuration in the controller, or
 * an interrupt endpoint: then `interval` is its bInterval (not 0). */
static int add_endpoint(struct dev *d, unsigned address, unsigned mps, unsigned burst, unsigned interval);
static int add_bulk(struct dev *d, unsigned address, unsigned mps, unsigned burst)
{
    return add_endpoint(d, address, mps, burst, 0);
}

static int add_endpoint(struct dev *d, unsigned address, unsigned mps, unsigned burst, unsigned interval)
{
    unsigned dci = 2 * (address & 15) + (address >> 7);
    struct ring *r = &d->ring[dci];
    if (r->trb) {                               /* opened before: the same ring, from its start */
        memset((void *)r->trb, 0, (NTRB - 1) * sizeof(struct trb));
        r->enq = 0;
        r->cycle = 1;
        r->trb[NTRB - 1].control = TRB_LINK << 10 | 1u << 1 | 0;
    } else if (ring_init(r))
        return -ENOMEM;
    if (interval && (d->eps & (1u << dci)) && !(d->reconfigured & (1u << dci))) {
        /* An interrupt endpoint that is configured already stays configured:
         * dropping and adding it sets the controller's sequence number back
         * but not the device's, and every transfer after that is an error
         * (seen with the L515's motion sensor; its endpoint does not take
         * CLEAR_FEATURE(halt) as a bulk one does). Stopped, with the ring
         * from its start, it goes on where it was. A halted one had an
         * error: there both sides start again. And after the driver's
         * SET_CONFIGURATION the device starts from zero: then the endpoint
         * is dropped and added below, as a bulk one. */
        unsigned state = ctx(d->out, dci)[0] & 7;
        if (state == 1)
            command(0, 0, 15u << 10 | dci << 16 | (uint32_t)d->slot << 24, 0);      /* Stop Endpoint */
        else if (state == 2) {
            command(0, 0, 14u << 10 | dci << 16 | (uint32_t)d->slot << 24, 0);      /* Reset Endpoint */
            control(d, 0x02, 1, 0, (uint16_t)address, 0, 0);
        }
        int code = command(r->phys | 1, 0, 16u << 10 | dci << 16 | (uint32_t)d->slot << 24, 0);   /* Set TR Dequeue Pointer */
        if (code != 1) {
            printf("devusb: endpoint %02x: cannot start its ring again (code %d, state %u)\n", address, code, state);
            return -EIO;
        }
        d->int_mps[dci] = (uint16_t)mps;
        return 0;
    }
    static uint64_t in_phys;
    static volatile uint8_t *in;
    if (!in)
        in = dma(64 * 33, 64, &in_phys);
    if (!in)
        return -ENOMEM;
    memset((void *)in, 0, 64 * 33);
    static unsigned entries = 1;
    if (dci > entries)
        entries = dci;
    /* An endpoint that is configured already is dropped and added in one
     * command: that also sets the controller's data toggle (or sequence
     * number) back, as CLEAR_FEATURE(halt) did in the device. */
    if (d->eps & (1u << dci))
        ctx(in, 0)[0] = 1u << dci;
    d->eps |= 1u << dci;
    d->reconfigured &= ~(1u << dci);
    ctx(in, 0)[1] = 1u | 1u << dci;                            /* the slot, and this endpoint */
    slot_context(ctx(in, 1), d, entries);
    volatile uint32_t *c = ctx(in, 1 + dci);
    d->int_mps[dci] = interval ? (uint16_t)mps : 0;
    if (interval) {
        /* The controller counts the interval as a power of two of 125 us:
         * high and super speed devices give that exponent (plus one), full
         * and low speed ones a number of milliseconds. */
        unsigned exp = interval - 1;
        if (d->speed == 1 || d->speed == 2)
            for (exp = 3; exp < 10 && (1u << (exp - 2)) <= interval; exp++)
                ;
        if (exp > 15)
            exp = 15;
        c[0] = exp << 16;
        c[1] = 3u << 1 | ((address & 0x80) ? 7u : 3u) << 3 | mps << 16;
    } else {
        c[1] = 3u << 1 | ((address & 0x80) ? 6u : 2u) << 3 | (burst - 1) << 8 | mps << 16;
    }
    uint64_t deq = d->ring[dci].phys | 1;
    c[2] = (uint32_t)deq;
    c[3] = (uint32_t)(deq >> 32);
    c[4] = interval ? mps << 16 | mps : 16 * 1024;             /* most in an interval; average TRB length (bulk: a guess) */
    int code = command(in_phys, 0, TRB_CONFIGURE << 10 | (uint32_t)d->slot << 24, 0);
    if (code != 1) {
        printf("devusb: configure endpoint %02x failed (code %d)\n", address, code);
        return -EIO;
    }
    return 0;
}

/* One transfer on a bulk endpoint from or to DMA memory. Returns the
 * number of bytes moved, or a negative error; *shortp says whether the
 * device ended the transfer early (a short packet). */
static long bulk(struct dev *d, unsigned address, uint64_t phys, unsigned len, int ms, int *shortp)
{
    unsigned dci = 2 * (address & 15) + (address >> 7);
    uint64_t at = ring_put(&d->ring[dci], phys, len, TRB_NORMAL << 10 | 1u << 2 | 1u << 5);  /* ISP, IOC */
    wr32(dbell, d->slot * 4, dci);
    int code = wait_event(TRB_EV_TRANSFER, at, ms, 0);
    if (code != 1 && code != 13) {
        if (code > 0)
            ep_restart(d, dci, &d->ring[dci]);
        return code < 0 ? -ETIMEDOUT : -EIO - code;
    }
    if (shortp)
        *shortp = code == 13;
    return (long)len - (long)(last_event.status & 0xffffff);
}

/* DMA memory that does not cross a 64 KiB boundary (a TRB's buffer must not). */
static void *dma_within_64k(size_t len, uint64_t *phys)
{
    uint64_t p;
    uint8_t *v = dma(2 * len, 64, &p);
    if (!v)
        return 0;
    size_t skip = ((p & 0xffff) + len > 0x10000) ? 0x10000 - (p & 0xffff) : 0;
    *phys = p + skip;
    return v + skip;
}

static void hex(const char *label, const uint8_t *b, unsigned n)
{
    printf("%s", label);
    for (unsigned i = 0; i < n; i++)
        printf(" %02x", b[i]);
    printf("\n");
}

#define L515_IF         2               /* the depth stream's VideoStreaming interface */
#define L515_EP         0x82
#define CHUNK           32768
#define FRAME_MAX       (1024 * 768 * 2)

static uint8_t l515_frame[FRAME_MAX + CHUNK];

/* Streaming (arg1 == 3). The capture loop must never wait, so a second
 * thread does the sending. The two share two frame buffers: when the sender
 * wants a frame, the loop hands it the one just completed and goes on in the
 * other. Frames that arrive while one is on its way to the client are
 * dropped: the client gets the newest the network has time for.
 *
 * To the client, each frame is this header and then `bytes` of picture:
 * 16-bit little-endian depths in units of 1/4 mm, 0 for none, row by row.
 * The camera sends its picture lying on its side, 480 wide and 640 high;
 * the sender turns it upright, 640 x 480, before it goes out. */
#define L515_PORT       5150
#define DEPTH_W         480
#define DEPTH_H         640
#define DEPTH_BYTES     (DEPTH_W * DEPTH_H * 2)
struct l515_header {
    char        magic[4];               /* "L515" */
    uint32_t    header_bytes;           /* 32 */
    uint16_t    width, height;
    uint32_t    number;                 /* counts the camera's frames: gaps are frames not sent */
    uint32_t    bytes;                  /* of picture after this header */
    uint32_t    damaged;                /* frames of a wrong size so far */
    uint64_t    time_us;                /* since boot, when the frame was complete */
};
_Static_assert(sizeof(struct l515_header) == 32, "the header the PC program expects");
static uint8_t frame2[FRAME_MAX + CHUNK];
static uint8_t *volatile out_frame;     /* the frame the sender has */
static volatile unsigned out_number, out_damaged, want_frame;
static volatile uint64_t out_time;
static sem_t out_ready;

/* what a sender thread serves: the L515's depth picture, or a camera's */
struct served { int port; char magic[4]; unsigned width, height, bytes; int turn; };

static void *l515_sender(void *arg)
{
    const struct served *sv = arg;
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons((uint16_t)sv->port) };
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&any, sizeof(any)) < 0 || listen(l, 1) < 0) {
        printf("devusb: cannot listen on port %d (error %d)\n", sv->port, errno);
        return 0;
    }
    printf("devusb: %.4s frames, %u x %u, on TCP port %d\n", sv->magic, sv->width, sv->height, sv->port);
    for (;;) {
        int c = accept(l, 0, 0);
        if (c < 0) {
            usleep(100000);
            continue;
        }
        unsigned sent = 0, first = 0;
        uint64_t start = ClockTime();
        for (;;) {
            want_frame = 1;
            sem_wait(&out_ready);
            static uint16_t upright[DEPTH_W * DEPTH_H];
            const uint8_t *picture = out_frame;
            if (sv->turn) {                                     /* a quarter turn, anticlockwise */
                const uint16_t *in = (const uint16_t *)(const void *)out_frame;
                for (unsigned y = 0; y < DEPTH_W; y++)
                    for (unsigned x = 0; x < DEPTH_H; x++)
                        upright[y * DEPTH_H + x] = in[x * DEPTH_W + (DEPTH_W - 1 - y)];
                picture = (const uint8_t *)upright;
            }
            struct l515_header h = { { sv->magic[0], sv->magic[1], sv->magic[2], sv->magic[3] }, sizeof(h),
                                     (uint16_t)sv->width, (uint16_t)sv->height, out_number,
                                     sv->bytes, out_damaged, out_time / 1000 };
            if (send(c, &h, sizeof(h), 0) != (long)sizeof(h) ||
                send(c, picture, sv->bytes, 0) != (long)sv->bytes)
                break;
            if (!sent++)
                first = out_number;
        }
        close(c);
        unsigned long ms = (unsigned long)((ClockTime() - start) / 1000000);
        printf("devusb: client gone: %u frames sent of %u in %lu ms\n", sent, out_number - first + 1, ms);
    }
}


/* A coarse picture of a depth frame in characters, and its range. */
static void show_depth(const uint8_t *f, unsigned w, unsigned h)
{
    static const char shade[] = " .:-=+*#%@";
    unsigned lo = 0xffff, hi = 0, zero = 0;
    uint64_t sum = 0;
    for (unsigned i = 0; i < w * h; i++) {
        unsigned v = f[2 * i] | f[2 * i + 1] << 8;
        if (!v) { zero++; continue; }
        if (v < lo) lo = v;
        if (v > hi) hi = v;
        sum += v;
    }
    unsigned n = w * h - zero;
    printf("l515: %u x %u, %u of %u pixels have a depth; values %u to %u, mean %u (units of 1/4 mm)\n",
           w, h, n, w * h, n ? lo : 0, hi, n ? (unsigned)(sum / n) : 0);
    if (!n || hi == lo)
        return;
    for (unsigned y = 0; y < 24; y++) {
        char line[65];
        for (unsigned x = 0; x < 64; x++) {
            unsigned px = x * w / 64, py = y * h / 24;
            unsigned v = f[2 * (py * w + px)] | f[2 * (py * w + px) + 1] << 8;
            line[x] = v ? shade[1 + (uint64_t)(v - lo) * 8 / (hi - lo + 1)] : ' ';
        }
        line[64] = 0;
        printf("  |%s|\n", line);
    }
}

static void l515_capture(struct dev *d)
{
    uint8_t pc[48];
    unsigned plen = 0;

    if (control(d, 0x00, 9, 1, 0, 0, 0)) {                      /* SET_CONFIGURATION 1 */
        printf("l515: SET_CONFIGURATION failed\n");
        return;
    }
    if (add_bulk(d, L515_EP, 1024, 16))
        return;

    /* UVC: negotiate the stream with the probe control, then commit it.
     * The control's size depends on the UVC version: ask (GET_LEN). */
    uint8_t l2[2] = { 0, 0 };
    if (!control(d, 0xa1, 0x85, 1 << 8, L515_IF, 2, l2))
        plen = l2[0] | l2[1] << 8;
    printf("l515: probe control length %u\n", plen);
    if (plen != 26 && plen != 34 && plen != 48)
        plen = 34;
    memset(pc, 0, sizeof(pc));
    int r = control(d, 0xa1, 0x81, 1 << 8, L515_IF, (uint16_t)plen, pc);      /* GET_CUR */
    printf("l515: GET_CUR(probe) %d\n", r);
    hex("l515: probe now:", pc, plen);
    pc[0] = 1; pc[1] = 0;                                       /* bmHint: keep the frame interval */
    pc[2] = 1;                                                  /* format 1: Z16 */
    pc[3] = 1;                                                  /* frame 1: 480 x 640 as the device counts */
    pc[4] = 0x15; pc[5] = 0x16; pc[6] = 0x05; pc[7] = 0;        /* 333333 x 100 ns: 30 a second */
    r = control(d, 0x21, 0x01, 1 << 8, L515_IF, (uint16_t)plen, pc);          /* SET_CUR */
    printf("l515: SET_CUR(probe) %d\n", r);
    r = control(d, 0xa1, 0x81, 1 << 8, L515_IF, (uint16_t)plen, pc);
    printf("l515: GET_CUR(probe) %d\n", r);
    hex("l515: probe answer:", pc, plen);
    unsigned frame_size = le32(pc + 18), payload = le32(pc + 22);
    printf("l515: format %u frame %u, interval %u, frame size %u, payload size %u\n",
           pc[2], pc[3], le32(pc + 4), frame_size, payload);
    r = control(d, 0x21, 0x01, 2 << 8, L515_IF, (uint16_t)plen, pc);          /* SET_CUR(commit) */
    printf("l515: SET_CUR(commit) %d\n", r);
    if (r)
        return;

    uint64_t buf_phys;
    uint8_t *buf = dma_within_64k(CHUNK, &buf_phys);
    if (!buf)
        return;

    /* The vendor interface ("hardware monitor"): a command out, the answer
     * in. GVD (0x10) returns the firmware's version block. A way to see that
     * bulk transfers work at all, and the lidar's own control channel. */
    if (!add_bulk(d, 0x01, 1024, 16) && !add_bulk(d, 0x81, 1024, 16)) {
        static const uint8_t gvd[24] = { 20, 0, 0xab, 0xcd, 0x10, 0, 0, 0 };
        memcpy(buf, gvd, sizeof(gvd));
        long n = bulk(d, 0x01, buf_phys, sizeof(gvd), 1000, 0);
        printf("l515: command out: %ld (endpoint state %u)\n", n, (unsigned)(ctx(d->out, 2)[0] & 7));
        memset(buf, 0, 1024);
        n = bulk(d, 0x81, buf_phys, 1024, 1000, 0);
        printf("l515: answer in: %ld (endpoint state %u)\n", n, (unsigned)(ctx(d->out, 3)[0] & 7));
        if (n > 0)
            hex("l515: answer:", buf, n < 48 ? (unsigned)n : 48);
    }
    /* One plain transfer on the depth endpoint into uncached memory, as the
     * command channel's: tells "the camera does not send" from "the ring of
     * cached buffers is not serviced". */
    {
        volatile uint32_t *c5 = ctx(d->out, 5);
        printf("l515: endpoint 82 context %08x %08x %08x %08x %08x\n", c5[0], c5[1], c5[2], c5[3], c5[4]);
        int sh = 0;
        long n = bulk(d, L515_EP, buf_phys, CHUNK, 2000, &sh);
        printf("l515: one transfer on 82: %ld (short %d, endpoint state %u)\n", n, sh, (unsigned)(c5[0] & 7));
        if (n > 0)
            hex("l515: it starts:", buf, 32);
    }
    /* The stream is a row of payloads: a header (its length, flags: bit 0
     * toggles with every frame, bit 1 marks the frame's end), then data. A
     * payload ends with a short packet or at `payload` bytes.
     *
     * The lidar sends 18 MB a second and drops what is not fetched in time,
     * so the endpoint's ring is kept full of TRBs, each with a buffer of its
     * own, and the event ring is read without sleeping. */
    #define NBUF 16
    uint64_t sb_phys;
    uint8_t *sb = nsk_dma_alloc_cached((NBUF + 1) * CHUNK, &sb_phys);  /* cached: uncached reads are too slow for 18 MB/s */
    if ((void *)sb == MAP_FAILED) {
        printf("l515: no memory for the stream buffers\n");
        return;
    }
    memset(sb, 0, (NBUF + 1) * CHUNK);
    nsk_dma_sync(sb, (NBUF + 1) * CHUNK);
    sb_phys += bus_offset;
    size_t skip = (CHUNK - (sb_phys & (CHUNK - 1))) & (CHUNK - 1);  /* each buffer inside one 32 KiB block */
    sb += skip;
    sb_phys += skip;
    struct ring *sr = &d->ring[5];
    static int slot_buf[NTRB];
    for (int i = 0; i < NBUF; i++) {
        slot_buf[sr->enq] = i;
        ring_put(sr, sb_phys + (uint64_t)i * CHUNK, CHUNK, TRB_NORMAL << 10 | 1u << 2 | 1u << 5);
    }
    wr32(dbell, d->slot * 4, 5);

    unsigned in_payload = 0, got = 0, frames = 0, payloads = 0, saved = 0, flags = 0, bad = 0, damaged = 0, idle = 0;
    uint64_t start = ClockTime(), total = 0, last_frame = start;
    uint8_t *frame = l515_frame;                                /* the one being put together */
    if (stream) {
        pthread_t t;
        static const struct served depth = { L515_PORT, { 'L', '5', '1', '5' }, DEPTH_H, DEPTH_W, DEPTH_BYTES, 1 };
        if (pthread_create(&t, 0, l515_sender, (void *)&depth)) {
            printf("l515: cannot start the sender thread\n");
            return;
        }
    }
    static uint8_t header[256];
    unsigned sizes[12];
    static unsigned ev_seen[64], ep_seen[32], ev_other;
    printf("l515: stream buffers at bus %lx, ring at %lx, endpoint 82 state %u\n", (unsigned long)sb_phys,
           (unsigned long)sr->phys, (unsigned)(ctx(d->out, 5)[0] & 7));
    while (stream || (!saved && frames < 12 && ClockTime() - start < 6000000000ull)) {
        struct event e;
        if (!event_get(&e)) {
            events_wait(0);
            if (stream && ((++idle & 0xfffff) == 0 || irq_chid >= 0) && ClockTime() - last_frame > 5000000000ull) {
                printf("l515: no frame for 5 s, giving up (endpoint 82 state %u, dequeue %08x%08x, "
                       "buffers at bus %lx, USBSTS %08x, PORTSC %08x)\n",
                       (unsigned)(ctx(d->out, 5)[0] & 7), (unsigned)ctx(d->out, 5)[3],
                       (unsigned)(ctx(d->out, 5)[2] & ~15u), (unsigned long)sb_phys,
                       rd32(op, USBSTS), rd32(op, PORTSC(d->root_port - 1)));
                break;
            }
            continue;
        }
        ev_seen[(e.control >> 10) & 0x3f]++;
        if (((e.control >> 10) & 0x3f) == TRB_EV_TRANSFER)
            ep_seen[(e.control >> 16) & 0x1f]++;
        if (((e.control >> 10) & 0x3f) != TRB_EV_TRANSFER || ((e.control >> 16) & 0x1f) != 5) {
            if (ev_other++ < 8)
                printf("l515: other event: type %u endpoint %u code %u param %lx\n", (e.control >> 10) & 0x3f,
                       (e.control >> 16) & 0x1f, e.status >> 24, (unsigned long)e.param);
            continue;
        }
        unsigned cc = e.status >> 24;
        unsigned at = (unsigned)((e.param - sr->phys) / sizeof(struct trb));
        if (at >= NTRB || (cc != 1 && cc != 13)) {
            printf("l515: transfer error %u\n", cc);
            if (++bad > 3)
                break;
            continue;
        }
        int b = slot_buf[at];
        const uint8_t *p = sb + (size_t)b * CHUNK;
        unsigned len = CHUNK - (e.status & 0xffffff);
        nsk_dma_sync(p, CHUNK);                                 /* forget what the cache held of this buffer */
        total += len;
        if (!in_payload && len >= 2) {
            unsigned hl = p[0] > len ? len : p[0];
            flags = p[1];
            if (!payloads)
                memcpy(header, p, hl);
            payloads++;
            if (got + (len - hl) <= FRAME_MAX + CHUNK)
                memcpy(frame + got, p + hl, len - hl);
            got += len - hl;
        } else {
            if (got + len <= FRAME_MAX + CHUNK)
                memcpy(frame + got, p, len);
            got += len;
        }
        in_payload += len;
        if (cc == 13 || (payload && in_payload >= payload) || len == 0) {
            in_payload = 0;                                     /* the payload is complete */
            if (flags & 2) {                                    /* and with it the frame */
                if (frames < 12)
                    sizes[frames] = got;                        /* printed afterwards: printing costs frames */
                frames++;
                if (stream) {
                    last_frame = ClockTime();
                    if (got != DEPTH_BYTES) {
                        damaged++;
                    } else if (want_frame) {                    /* the sender takes this one */
                        want_frame = 0;
                        out_frame = frame;
                        out_number = frames;
                        out_damaged = damaged;
                        out_time = last_frame;
                        frame = frame == l515_frame ? frame2 : l515_frame;
                        sem_post(&out_ready);
                    }
                    got = 0;
                } else if (got == 640 * 480 * 2 && frames >= 8)
                    saved = got;
                else
                    got = 0;
            }
        }
        nsk_dma_sync(p, CHUNK);                                 /* nothing of it in the cache while the device writes */
        slot_buf[sr->enq] = b;                                  /* the buffer goes back on the ring */
        ring_put(sr, sb_phys + (uint64_t)b * CHUNK, CHUNK, TRB_NORMAL << 10 | 1u << 2 | 1u << 5);
        wr32(dbell, d->slot * 4, 5);
    }
    unsigned long ms = (unsigned long)((ClockTime() - start) / 1000000);
    printf("l515: events by type:");
    for (int i = 0; i < 64; i++)
        if (ev_seen[i])
            printf(" %d:%u", i, ev_seen[i]);
    printf("; transfer events by endpoint:");
    for (int i = 0; i < 32; i++)
        if (ep_seen[i])
            printf(" %d:%u", i, ep_seen[i]);
    printf("; endpoint 82 state %u, USBSTS %08x\n", (unsigned)(ctx(d->out, 5)[0] & 7), rd32(op, USBSTS));
    printf("l515: frame sizes:");
    for (unsigned i = 0; i < frames && i < 12; i++)
        printf(" %u", sizes[i]);
    printf("\n");
    printf("l515: %u payloads, %u frames, %lu bytes in %lu ms (%lu KiB/s)\n", payloads, frames,
           (unsigned long)total, ms, ms ? (unsigned long)(total / 1024 * 1000 / ms) : 0);
    hex("l515: first payload header:", header, header[0]);
    control(d, 0x02, 1, 0, L515_EP, 0, 0);                      /* CLEAR_FEATURE(halt): how a bulk stream is stopped */
    if (!saved)
        return;
    show_depth(frame, 480, 640);
    int fd = open("/sd/l515.z16", O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        printf("l515: cannot create /sd/l515.z16\n");
        return;
    }
    unsigned done = 0;
    while (done < saved) {
        long w = write(fd, frame + done, saved - done > 480 ? 480 : saved - done);
        if (w <= 0)
            break;
        done += (unsigned)w;
    }
    close(fd);
    printf("l515: %u bytes stored as /sd/l515.z16 (480 x 640, 16 bits, little endian)\n", done);
}


/* ---- EHCI ---- */

#define E_USBCMD        0x00
#define  EC_RUN         (1u << 0)
#define  EC_RESET       (1u << 1)
#define  EC_ASE         (1u << 5)
#define E_USBSTS        0x04
#define  ES_HALTED      (1u << 12)
#define E_USBINTR       0x08
#define E_CTRLDSSEG     0x10
#define E_ASYNCLIST     0x18
#define E_CONFIGFLAG    0x40
#define E_PORTSC(i)     (0x44 + 4 * (i))
#define  EP_CCS         (1u << 0)
#define  EP_CHANGES     ((1u << 1) | (1u << 3) | (1u << 5))
#define  EP_PED         (1u << 2)
#define  EP_PR          (1u << 8)
#define  EP_PP          (1u << 12)
#define  EP_OWNER       (1u << 13)

struct qh  { uint32_t link, ep_char, ep_caps, cur, next, alt, token, buf[5], buf_hi[5]; };
struct qtd { uint32_t next, alt, token, buf[5], buf_hi[5]; };

static volatile struct qh *async_head;
static uint64_t async_head_phys;
static unsigned next_addr = 1;
static volatile uint8_t *setup_buf;
static uint64_t setup_phys;

static volatile struct qh *new_qh(uint64_t *phys)
{
    volatile struct qh *q = dma(64, 64, phys);
    if (!q)
        return 0;
    q->next = q->alt = 1;                                       /* terminate */
    q->token = 0x40;                                            /* halted: nothing to do yet */
    return q;
}

static void qh_link(volatile struct qh *q, uint64_t phys)
{
    q->link = async_head->link;
    __asm__ volatile("dmb sy" ::: "memory");
    async_head->link = (uint32_t)phys | 2;                      /* type: QH */
}

static void qh_set(struct dev *d, unsigned addr, unsigned mps)
{
    volatile struct qh *q = (volatile struct qh *)d->qh;
    q->ep_char = addr | 2u << 12 /* high speed */ | 1u << 14 /* take the toggle from the qTD */ |
                 mps << 16 | 8u << 28;
    q->ep_caps = 1u << 30;                                      /* one transaction per microframe */
}

static volatile struct qtd *new_qtd(uint64_t *phys, uint32_t token, uint64_t buf)
{
    volatile struct qtd *t = dma(64, 32, phys);
    if (!t)
        return 0;
    t->next = t->alt = 1;
    t->token = token;
    t->buf[0] = (uint32_t)buf;
    for (int i = 1; i < 5; i++)
        t->buf[i] = ((uint32_t)buf + 4096u * (unsigned)i) & ~0xfffu;
    return t;
}

static int ehci_control(struct dev *d, uint8_t rt_, uint8_t req, uint16_t value, uint16_t index,
                        uint16_t len, void *buf)
{
    int in = rt_ & 0x80;
    uint64_t setup = (uint64_t)rt_ | (uint64_t)req << 8 | (uint64_t)value << 16 |
                     (uint64_t)index << 32 | (uint64_t)len << 48;
    memcpy((void *)setup_buf, &setup, 8);
    if (!in && len)
        memcpy(dbuf, buf, len);
    uint64_t p[3];
    volatile struct qtd *t[3];
    unsigned n = 0;
    t[n] = new_qtd(&p[n], 8u << 16 | 2u << 8 | 3u << 10 | 0x80, setup_phys);
    n++;
    if (len) {
        t[n] = new_qtd(&p[n], (uint32_t)len << 16 | (in ? 1u : 0u) << 8 | 3u << 10 | 0x80 | 1u << 31, dbuf_phys);
        n++;
    }
    t[n] = new_qtd(&p[n], (in && len ? 0u : 1u) << 8 | 3u << 10 | 0x80 | 1u << 15 | 1u << 31, 0);
    n++;
    for (unsigned i = 0; i < n; i++)
        if (!t[i])
            return -ENOMEM;
    for (unsigned i = 0; i + 1 < n; i++)
        t[i]->next = (uint32_t)p[i + 1];
    volatile struct qh *q = (volatile struct qh *)d->qh;
    q->token = 0;                                               /* overlay idle, not halted */
    q->alt = 1;
    __asm__ volatile("dmb sy" ::: "memory");
    q->next = (uint32_t)p[0];                                   /* the controller picks it up */
    int ok = 0;
    for (int i = 0; i < 20000; i++) {
        uint32_t tok = t[n - 1]->token;
        if (!(tok & 0x80)) {
            ok = 1;
            break;
        }
        for (unsigned k = 0; k + 1 < n; k++)
            if (t[k]->token & 0x40)
                goto failed;                                    /* halted: STALL or errors */
        usleep(100);
    }
    if (ok) {
        for (unsigned k = 0; k < n; k++)
            if (t[k]->token & 0x7c)
                goto failed;
        if (in && len)
            memcpy(buf, dbuf, len);
        return 0;
    }
failed:
    return -EIO;
}

static int ehci_address_device(struct dev *d)
{
    d->qh = (volatile uint32_t *)new_qh(&d->qh_phys);
    if (!d->qh)
        return -ENOMEM;
    d->mps0 = 64;                                               /* fixed for high speed */
    qh_set(d, 0, 64);
    qh_link((volatile struct qh *)d->qh, d->qh_phys);
    unsigned addr = next_addr++;
    if (control(d, 0x00, 5, (uint16_t)addr, 0, 0, 0)) {         /* SET_ADDRESS */
        printf("devusb: SET_ADDRESS failed\n");
        return -EIO;
    }
    usleep(10000);
    qh_set(d, addr, 64);
    d->addr = (int)addr;
    d->slot = (int)addr;                                        /* shows in the printout */
    return 0;
}

static void ehci_ports(unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        uint32_t v = rd32(op, E_PORTSC(i));
        wr32(op, E_PORTSC(i), (v & ~EP_CHANGES) | EP_PP);       /* power */
    }
    usleep(300000);
    for (unsigned i = 0; i < n; i++) {
        uint32_t v = rd32(op, E_PORTSC(i));
        printf("devusb: port %u: PORTSC %08x (%s, power %s)\n", i + 1, v,
               (v & EP_CCS) ? "device connected" : "nothing connected", (v & EP_PP) ? "on" : "off");
        if (!(v & EP_CCS))
            continue;
        if (((v >> 10) & 3) == 1) {                             /* K state: a low-speed device */
            wr32(op, E_PORTSC(i), (v & ~EP_CHANGES) | EP_OWNER);
            printf("devusb: port %u: low speed, left to the companion controller\n", i + 1);
            continue;
        }
        wr32(op, E_PORTSC(i), (v & ~(EP_CHANGES | EP_PED)) | EP_PR);
        usleep(60000);
        v = rd32(op, E_PORTSC(i));
        wr32(op, E_PORTSC(i), v & ~(EP_CHANGES | EP_PR | EP_PED));
        for (int k = 0; k < 50 && (rd32(op, E_PORTSC(i)) & EP_PR); k++)
            usleep(1000);
        usleep(20000);
        v = rd32(op, E_PORTSC(i));
        if (!(v & EP_PED)) {                                    /* not high speed: hand it over */
            wr32(op, E_PORTSC(i), (v & ~EP_CHANGES) | EP_OWNER);
            printf("devusb: port %u: full speed, left to the companion controller\n", i + 1);
            continue;
        }
        wr32(op, E_PORTSC(i), v);       /* clears the change bits (written as 1); a 0 in "enabled" would disable the port */
        enumerate(3, 0, (int)i + 1, 0, 0, 0);
    }
}

static int ehci_main(uint64_t base)
{
    cap = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base);
    if ((void *)cap == MAP_FAILED) {
        printf("devusb: cannot map %lx\n", (unsigned long)base);
        return 1;
    }
    uint32_t caplen = *(volatile uint8_t *)(cap + CAPLENGTH);
    uint32_t hcs = rd32(cap, HCSPARAMS1), hcc = rd32(cap, HCCPARAMS1);
    if (caplen < 0x10 || caplen > 0x40 || (hcs & 0xf) == 0) {
        printf("devusb: nothing like an EHCI at %lx (CAPLENGTH %x, HCSPARAMS %08x)\n",
               (unsigned long)base, caplen, hcs);
        return 1;
    }
    op = cap + caplen;
    unsigned nports = hcs & 0xf;
    printf("devusb: EHCI %x.%02x at %lx: %u ports, 64-bit %s\n", *(volatile uint16_t *)(cap + 2) >> 8,
           *(volatile uint16_t *)(cap + 2) & 0xff, (unsigned long)base, nports, (hcc & 1) ? "yes" : "no");
    wr32(op, E_USBCMD, rd32(op, E_USBCMD) & ~EC_RUN);
    for (int i = 0; i < 200 && !(rd32(op, E_USBSTS) & ES_HALTED); i++)
        usleep(1000);
    wr32(op, E_USBCMD, EC_RESET);
    for (int i = 0; i < 500 && (rd32(op, E_USBCMD) & EC_RESET); i++)
        usleep(1000);
    if (rd32(op, E_USBCMD) & EC_RESET) {
        printf("devusb: EHCI reset did not finish\n");
        return 1;
    }
    pool_size = 1024 * 1024;
    pool = nsk_dma_alloc(pool_size, &pool_phys);
    if ((void *)pool == MAP_FAILED) {
        printf("devusb: no DMA memory (%d)\n", errno);
        return 1;
    }
    if ((pool_phys + pool_size) >> 32)
        printf("devusb: DMA memory above 4 GB (%lx): this EHCI code uses 32-bit addresses\n", (unsigned long)pool_phys);
    dbuf = dma(4096, 4096, &dbuf_phys);
    setup_buf = dma(64, 64, &setup_phys);
    async_head = new_qh(&async_head_phys);
    if (!dbuf || !setup_buf || !async_head)
        return 1;
    async_head->ep_char = 1u << 15;                             /* the head of the reclamation list */
    async_head->link = (uint32_t)async_head_phys | 2;
    if (hcc & 1)
        wr32(op, E_CTRLDSSEG, 0);
    wr32(op, E_USBINTR, 0);
    wr32(op, E_ASYNCLIST, (uint32_t)async_head_phys);
    wr32(op, E_USBCMD, 8u << 16 | EC_ASE | EC_RUN);             /* interrupt threshold 8 microframes */
    wr32(op, E_CONFIGFLAG, 1);                                  /* ports to this controller */
    for (int i = 0; i < 100 && (rd32(op, E_USBSTS) & ES_HALTED); i++)
        usleep(1000);
    if (rd32(op, E_USBSTS) & ES_HALTED) {
        printf("devusb: EHCI does not run (USBSTS %08x)\n", rd32(op, E_USBSTS));
        return 1;
    }
    ehci_ports(nports);
    wr32(op, E_USBCMD, rd32(op, E_USBCMD) & ~(EC_RUN | EC_ASE | (1u << 4)));  /* not to leave it using our memory */
    printf("devusb: done\n");
    return 0;
}


/* ---- a UVC camera on EHCI: isochronous transfers ----
 *
 * Most USB 2.0 cameras send their pictures over an isochronous endpoint: in
 * every microframe (125 us) the camera may send one packet of up to
 * 3 x 1024 bytes, nothing is acknowledged and nothing is repeated.
 *
 * EHCI does this from its periodic schedule: a list of 1024 pointers, one
 * per frame (1 ms), each to an iTD that describes the eight transactions of
 * that frame's microframes. Here the list goes round NITD iTDs, each with a
 * buffer of its own: when the controller has passed a frame, its iTD is read
 * out and armed again for NITD ms later. So the loop below may be up to
 * NITD ms late, and no more.
 *
 * Each packet is a UVC payload: a header (its length, flags: bit 0 changes
 * with every picture, bit 1 marks the last packet of one), then data. */
#define E_FRINDEX       0x0c
#define E_PERIODICBASE  0x14
#define  EC_PSE         (1u << 4)
#define  ES_PSS         (1u << 14)
#define NITD            64
#define ITD_SPACE       3072                    /* buffer per microframe */
#define ITD_BUF         (8 * ITD_SPACE)         /* per iTD: six pages */
#define CAM_PORT        5151
#define CAM_W           640
#define CAM_H           480

struct itd { uint32_t next, tr[8], buf[7], buf_hi[7]; };

static void itd_arm(volatile struct itd *t, unsigned bytes)
{
    for (unsigned i = 0; i < 8; i++) {
        unsigned pos = i * ITD_SPACE;
        t->tr[i] = 1u << 31 | bytes << 16 | (pos >> 12) << 12 | (pos & 0xfff);    /* active */
    }
}

static void uvc_iso_capture(struct dev *d)
{
    static uint8_t cfg[4096];
    struct { unsigned alt, ep, mps, mult; } alts[8], *use = 0;
    unsigned nalts = 0, vs_if = 0, format = 0, frame_index = 0, is_vs = 0, cur_if = 0, cur_alt = 0, in_yuy2 = 0;

    if (get_descriptor(d, 2, 0, 0, cfg, 9))
        return;
    unsigned total = le16(cfg + 2);
    if (total > sizeof(cfg))
        total = sizeof(cfg);
    if (get_descriptor(d, 2, 0, 0, cfg, (uint16_t)total))
        return;
    for (const uint8_t *p = cfg; p + 2 <= cfg + total && p[0] >= 2 && p + p[0] <= cfg + total; p += p[0]) {
        if (p[1] == 4) {                                        /* interface */
            cur_if = p[2];
            cur_alt = p[3];
            is_vs = p[5] == 0x0e && p[6] == 2;
        } else if (p[1] == 0x24 && is_vs) {                     /* VideoStreaming descriptors */
            if (p[2] == 4) {
                in_yuy2 = !memcmp(p + 5, "YUY2", 4);
                if (in_yuy2)
                    format = p[3];
            } else if (p[2] == 6 || p[2] == 0x10) {
                in_yuy2 = 0;
            } else if (p[2] == 5 && in_yuy2 && le16(p + 5) == CAM_W && le16(p + 7) == CAM_H) {
                frame_index = p[3];
            }
        } else if (p[1] == 5 && is_vs && cur_alt && (p[3] & 3) == 1 && (p[2] & 0x80) && nalts < 8) {
            alts[nalts].alt = cur_alt;
            alts[nalts].ep = p[2];
            alts[nalts].mps = le16(p + 4) & 0x7ff;
            alts[nalts].mult = ((le16(p + 4) >> 11) & 3) + 1;
            nalts++;
            vs_if = cur_if;
        }
    }
    if (!nalts || !format || !frame_index) {
        printf("uvc: not a camera this driver can use (YUY2 %u x %u over an isochronous endpoint)\n", CAM_W, CAM_H);
        return;
    }
    if (control(d, 0x00, 9, cfg[5], 0, 0, 0)) {                 /* SET_CONFIGURATION */
        printf("uvc: SET_CONFIGURATION failed\n");
        return;
    }
    control(d, 0x01, 11, 0, (uint16_t)vs_if, 0, 0);             /* SET_INTERFACE: alternate 0, not streaming */

    uint8_t pc[26];                                             /* UVC 1.0 and 1.1 probe control */
    memset(pc, 0, sizeof(pc));
    pc[0] = 1;                                                  /* keep the frame interval */
    pc[2] = (uint8_t)format;
    pc[3] = (uint8_t)frame_index;
    pc[4] = 0x15; pc[5] = 0x16; pc[6] = 0x05;                   /* 333333 x 100 ns: 30 a second */
    int r = control(d, 0x21, 0x01, 1 << 8, (uint16_t)vs_if, sizeof(pc), pc);
    int r2 = control(d, 0xa1, 0x81, 1 << 8, (uint16_t)vs_if, sizeof(pc), pc);
    unsigned frame_size = le32(pc + 18), payload = le32(pc + 22);
    printf("uvc: probe %d %d: format %u frame %u, interval %u, frame size %u, payload size %u\n",
           r, r2, pc[2], pc[3], le32(pc + 4), frame_size, payload);
    r = control(d, 0x21, 0x01, 2 << 8, (uint16_t)vs_if, sizeof(pc), pc);       /* commit */
    if (r || frame_size != CAM_W * CAM_H * 2) {
        printf("uvc: commit failed (%d) or an unexpected frame size\n", r);
        return;
    }
    for (unsigned i = 0; i < nalts; i++)                        /* the smallest setting that carries it */
        if (alts[i].mps * alts[i].mult >= payload && (!use || alts[i].mps * alts[i].mult < use->mps * use->mult))
            use = &alts[i];
    if (!use)
        use = &alts[nalts - 1];
    unsigned per = use->mps * use->mult;
    printf("uvc: interface %u alternate %u: endpoint %02x, %u x %u bytes per microframe\n",
           vs_if, use->alt, use->ep, use->mps, use->mult);

    /* the periodic schedule */
    uint64_t list_phys, itd_phys, data_phys;
    volatile uint32_t *list = dma(4096, 4096, &list_phys);
    volatile uint8_t *itds = dma(NITD * 128, 64, &itd_phys);
    uint8_t *data = nsk_dma_alloc_cached(NITD * ITD_BUF, &data_phys);
    if (!list || !itds || (void *)data == MAP_FAILED || (data_phys & 0xfff) || (data_phys + NITD * ITD_BUF) >> 32) {
        printf("uvc: no memory for the schedule (or not below 4 GB)\n");
        return;
    }
    memset(data, 0, NITD * ITD_BUF);
    nsk_dma_sync(data, NITD * ITD_BUF);
    for (unsigned k = 0; k < NITD; k++) {
        volatile struct itd *t = (volatile struct itd *)(itds + k * 128);
        uint32_t b = (uint32_t)data_phys + k * ITD_BUF;
        t->next = 1;                                            /* nothing after it in this frame */
        t->buf[0] = b | (use->ep & 15) << 8 | (unsigned)d->addr;
        t->buf[1] = (b + 4096) | 1u << 11 | use->mps;           /* in */
        t->buf[2] = (b + 2 * 4096) | use->mult;
        for (unsigned i = 3; i < 6; i++)
            t->buf[i] = b + i * 4096;
        itd_arm(t, per);
    }
    for (unsigned f = 0; f < 1024; f++)
        list[f] = (uint32_t)itd_phys + (f % NITD) * 128;        /* type iTD */
    __asm__ volatile("dmb sy" ::: "memory");
    wr32(op, E_PERIODICBASE, (uint32_t)list_phys);
    wr32(op, E_USBCMD, rd32(op, E_USBCMD) | EC_PSE);
    for (int i = 0; i < 100 && !(rd32(op, E_USBSTS) & ES_PSS); i++)
        usleep(1000);
    if (!(rd32(op, E_USBSTS) & ES_PSS)) {
        printf("uvc: the periodic schedule does not start (USBSTS %08x)\n", rd32(op, E_USBSTS));
        return;
    }
    if (control(d, 0x01, 11, (uint16_t)use->alt, (uint16_t)vs_if, 0, 0)) {     /* SET_INTERFACE: the camera starts */
        printf("uvc: SET_INTERFACE %u failed\n", use->alt);
        return;
    }

    pthread_t th;
    static const struct served cam = { CAM_PORT, { 'Y', 'U', 'Y', '2' }, CAM_W, CAM_H, CAM_W * CAM_H * 2, 0 };
    if (pthread_create(&th, 0, l515_sender, (void *)&cam)) {
        printf("uvc: cannot start the sender thread\n");
        return;
    }

    uint8_t *frame = l515_frame;                                /* the picture being put together */
    unsigned got = 0, frames = 0, damaged = 0, fid = 2, bad = 0, idle = 0;
    unsigned long packets = 0, empty = 0, errors = 0, not_run = 0;
    uint64_t start = ClockTime(), last_frame = start, bytes = 0;
    int reported = 0;
    unsigned done = (rd32(op, E_FRINDEX) >> 3) & 1023;
    for (;;) {
        unsigned now = (rd32(op, E_FRINDEX) >> 3) & 1023;
        if (now == done) {
            usleep(4000);                       /* the schedule gives NITD ms: no need to spin */
            if ((++idle & 0xff) == 0 && ClockTime() - last_frame > 5000000000ull) {
                printf("uvc: no picture for 5 s: %lu packets, %lu empty, %lu with errors, %lu not run, "
                       "%u pictures, %u damaged, USBSTS %08x\n",
                       packets, empty, errors, not_run, frames, damaged, rd32(op, E_USBSTS));
                break;
            }
            continue;
        }
        for (; done != now; done = (done + 1) & 1023) {
            unsigned k = done % NITD;
            volatile struct itd *t = (volatile struct itd *)(itds + k * 128);
            const uint8_t *buf = data + k * ITD_BUF;
            nsk_dma_sync(buf, ITD_BUF);                         /* forget what the cache held of it */
            for (unsigned i = 0; i < 8; i++) {
                uint32_t tr = t->tr[i];
                const uint8_t *p = buf + i * ITD_SPACE;
                unsigned len = (tr >> 16) & 0xfff;
                if (tr & 1u << 31) {
                    not_run++;                                  /* we were late arming it */
                    continue;
                }
                if (tr & 7u << 28) {
                    errors++;
                    bad = 1;
                    continue;
                }
                if (len < 2 || p[0] < 2 || p[0] > len) {
                    empty++;
                    continue;
                }
                packets++;
                bytes += len;
                unsigned hl = p[0], flags = p[1];
                if ((flags & 1) != fid) {                       /* a new picture begins */
                    if (got && fid != 2)
                        damaged++;                              /* and the old one had no end */
                    fid = flags & 1;
                    got = 0;
                    bad = 0;
                }
                if (flags & 0x40)
                    bad = 1;
                if (got + (len - hl) <= FRAME_MAX)
                    memcpy(frame + got, p + hl, len - hl);
                got += len - hl;
                if (flags & 2) {                                /* the picture's last packet */
                    frames++;
                    last_frame = ClockTime();
                    if (got != frame_size || bad) {
                        damaged++;
                    } else if (want_frame) {                    /* the sender takes this one */
                        want_frame = 0;
                        out_frame = frame;
                        out_number = frames;
                        out_damaged = damaged;
                        out_time = last_frame;
                        frame = frame == l515_frame ? frame2 : l515_frame;
                        sem_post(&out_ready);
                    }
                    got = 0;
                    bad = 0;
                    fid = 2;                                    /* the next packet starts one */
                }
            }
            itd_arm(t, per);
            nsk_dma_sync(buf, ITD_BUF);                         /* nothing of it in the cache while the camera writes */
        }
        if (!reported && frames >= 60) {
            unsigned long ms = (unsigned long)((ClockTime() - start) / 1000000);
            printf("uvc: %u pictures in %lu ms, %u damaged; %lu packets (%lu KiB/s), %lu empty, %lu errors, %lu not run\n",
                   frames, ms, damaged, packets, ms ? (unsigned long)(bytes / 1024 * 1000 / ms) : 0,
                   empty, errors, not_run);
            reported = 1;
        }
    }
    control(d, 0x01, 11, 0, (uint16_t)vs_if, 0, 0);             /* stop the camera */
}

/* ---- the two controllers behind one interface ---- */

static int control(struct dev *d, uint8_t rt_, uint8_t req, uint16_t value, uint16_t index,
                   uint16_t len, void *buf)
{
    return ehci_mode ? ehci_control(d, rt_, req, value, index, len, buf)
                     : xhci_control(d, rt_, req, value, index, len, buf);
}

static int address_device(struct dev *d)
{
    return ehci_mode ? ehci_address_device(d) : xhci_address_device(d);
}

/* ---- bring-up ---- */

/* Print a port's link state whenever it changes, for `ms`; returns PORTSC. */
static uint32_t watch_port(unsigned i, unsigned ms)
{
    uint32_t last = 0xffffffff, v = 0;
    unsigned lines = 0;
    for (unsigned t = 0; t < ms; t++) {
        v = rd32(op, PORTSC(i));
        if (v != last && lines < 24) {
            printf("devusb: port %u: +%u ms PORTSC %08x (link state %u%s%s)\n", i + 1, t, v, PS_PLS(v),
                   (v & PS_CCS) ? ", connected" : "", (v & PS_PED) ? ", enabled" : "");
            lines++;
            last = v;
        }
        if ((v & PS_CCS) && (v & PS_PED))
            break;
        usleep(1000);
    }
    return v;
}

static void xhci_ports(void)
{
    for (unsigned i = 0; i < max_ports; i++) {
        uint32_t v = rd32(op, PORTSC(i));
        if (!(v & PS_PP))
            wr32(op, PORTSC(i), (v & PS_KEEP) | PS_PP);        /* power the port */
    }
    usleep(1000000);                                            /* USB 3 receiver detection takes a while */
    /* Two rounds: first the ports with a USB 3 link or one being trained,
     * then the others. A device with both kinds of link (a camera behind
     * the Pi 4's USB 2 hub, say) must get its USB 3 link before it is
     * found and addressed on the USB 2 side, or it stays there. */
    static uint8_t done_port[64];
    memset(done_port, 0, sizeof(done_port));
    for (unsigned round = 0, i = 0; round < 2; i = ++i < max_ports ? i : (round++, 0)) {
        if (i >= max_ports || i >= sizeof(done_port) || done_port[i])
            continue;
        uint32_t v = rd32(op, PORTSC(i));
        const int usb3 = ((v & PS_CCS) && PS_SPEED(v) >= 4) || (!(v & PS_CCS) && PS_PLS(v) != 5 && PS_PLS(v) != 4);
        if (round == 0 && !usb3)
            continue;
        done_port[i] = 1;
        printf("devusb: port %u: PORTSC %08x (%s, power %s, link state %u, speed %s)\n", i + 1, v,
               (v & PS_CCS) ? "device connected" : "nothing connected", (v & PS_PP) ? "on" : "off",
               PS_PLS(v), speed_name((int)PS_SPEED(v)));
        if (!(v & PS_CCS) && PS_PLS(v) != 5 && PS_PLS(v) != 4) {
            /* A USB 3 port that has seen a receiver but has no link: show what
             * it does for a while, then try a warm reset and look again. */
            v = watch_port(i, 2000);
            if (!(v & PS_CCS)) {
                printf("devusb: port %u: warm reset\n", i + 1);
                wr32(op, PORTSC(i), (v & PS_KEEP) | PS_WPR | (v & PS_CHANGES));
                v = watch_port(i, 3000);
            }
        }
        if (!(v & PS_CCS))
            continue;
        printf("devusb: port %u: connected, PORTSC %08x (speed %s, link state %u)\n", i + 1, v,
               speed_name((int)PS_SPEED(v)), PS_PLS(v));
        if (PS_SPEED(v) >= 4 || PS_PLS(v) == 6) {
            /* USB 3: the link trains by itself. If it is not enabled and in U0
             * (an "inactive" link after an error is the usual case), only a
             * warm reset brings it back. */
            /* Always once: a device left running by an earlier run (its
             * power stays on across a reboot on the Pi 5, where no boot
             * loader resets the ports) starts from its reset state. */
            for (int tries = 0; tries < 3 && (tries == 0 || !(v & PS_PED) || PS_PLS(v) != 0); tries++) {
                printf("devusb: port %u: warm reset (link state %u)\n", i + 1, PS_PLS(v));
                wr32(op, PORTSC(i), (v & PS_KEEP) | PS_WPR | (v & PS_CHANGES));
                for (int k = 0; k < 200; k++) {
                    usleep(5000);
                    v = rd32(op, PORTSC(i));
                    if (!(v & (PS_PR | PS_WPR)) && (v & PS_PED) && PS_PLS(v) == 0)
                        break;
                }
                wr32(op, PORTSC(i), (v & PS_KEEP) | (v & PS_CHANGES));
                v = rd32(op, PORTSC(i));
                printf("devusb: port %u: after the reset PORTSC %08x (link state %u)\n", i + 1, v, PS_PLS(v));
            }
        } else if (!(v & PS_PED)) {                             /* USB 2 ports need a reset */
            wr32(op, PORTSC(i), (v & PS_KEEP) | PS_PR | (v & PS_CHANGES));
            for (int k = 0; k < 100 && !(rd32(op, PORTSC(i)) & PS_PRC); k++)
                usleep(5000);
            v = rd32(op, PORTSC(i));
            wr32(op, PORTSC(i), (v & PS_KEEP) | (v & PS_CHANGES));  /* clear the change bits */
            v = rd32(op, PORTSC(i));
        }
        if (!(v & PS_PED)) {
            printf("devusb: port %u did not come up (PORTSC %08x)\n", i + 1, v);
            continue;
        }
        enumerate((int)PS_SPEED(v), 0, (int)i + 1, 0, 0, 0);
    }
}

/* ---- a UVC camera that streams over a bulk endpoint, on EHCI ----
 *
 * A camera made for USB 3 that sits in a USB 2 socket (the e-con See3CAM
 * cameras, for one) still streams over its bulk endpoint, at high speed.
 * On EHCI that is a queue head for the endpoint and a chain of transfer
 * descriptors, each for 16 KiB. The controller fills them one after the
 * other and stops at the first short packet, which is how a UVC payload
 * ends; then the chain is looked at, the picture data taken out and the
 * chain queued again. The data toggle lives in the queue head.
 *
 * The format is the first of 8 bit grey ("Y8  ", "GREY") or YUY2 that has
 * a 640 x 480 frame.
 */
#define EB_QTD_BYTES    16384u
#define EB_NQTD         24u
#define EB_QTD(i)       ((volatile struct qtd *)((volatile uint8_t *)qt + 64 * (i)))   /* 64 bytes apart */

static void uvc_ehci_bulk_capture(struct dev *d)
{
    static uint8_t cfg[4096];
    unsigned vs_if = 0, ep = 0, mps = 0, total, format = 0, frame_index = 0, bpp = 0, cur_format = 0, cur_bpp = 0;
    char magic[4] = { 'Y', 'U', 'Y', '2' };
    if (get_descriptor(d, 2, 0, 0, cfg, 9) || (total = le16(cfg + 2)) > sizeof(cfg) ||
        get_descriptor(d, 2, 0, 0, cfg, (uint16_t)total))
        return;
    int in_vs = 0, usable = 0;
    for (unsigned at = 9; at + 2 <= total; at += cfg[at]) {
        const uint8_t *q = cfg + at;
        if (q[0] < 2 || at + q[0] > total)
            break;
        if (q[1] == 4 && q[0] >= 9) {
            in_vs = q[5] == 0x0e && q[6] == 2;                  /* video, streaming */
            if (in_vs && !ep)
                vs_if = q[2];
        } else if (q[1] == 5 && q[0] >= 7 && in_vs && (q[3] & 3) == 2 && (q[2] & 0x80) && !ep) {
            ep = q[2];
            mps = le16(q + 4) & 0x7ff;
        } else if (q[1] == 0x24 && in_vs && q[2] == 4 && q[0] >= 27) {         /* a format, uncompressed */
            usable = !memcmp(q + 5, "Y8  ", 4) || !memcmp(q + 5, "GREY", 4) || !memcmp(q + 5, "YUY2", 4);
            cur_format = q[3];
            cur_bpp = q[21];
            if (usable && !format)
                memcpy(magic, memcmp(q + 5, "YUY2", 4) ? "Y8  " : "YUY2", 4);
        } else if (q[1] == 0x24 && in_vs && q[2] == 5 && q[0] >= 9 && usable && !format &&
                   le16(q + 5) == CAM_W && le16(q + 7) == CAM_H) {
            format = cur_format;
            frame_index = q[3];
            bpp = cur_bpp;
        }
    }
    if (!ep) {                                  /* no bulk stream: a webcam with isochronous endpoints */
        uvc_iso_capture(d);
        return;
    }
    if (!format) {
        printf("uvc: not a camera this driver can use (8 bit grey or YUY2, %u x %u)\n", CAM_W, CAM_H);
        return;
    }
    unsigned want = CAM_W * CAM_H * bpp / 8;
    printf("uvc: stream interface %u, bulk endpoint %02x, max packet %u; format %u (%.4s), frame %u\n",
           vs_if, ep, mps, format, magic, frame_index);
    if (control(d, 0x00, 9, cfg[5], 0, 0, 0)) {                 /* SET_CONFIGURATION */
        printf("uvc: SET_CONFIGURATION failed\n");
        return;
    }
    uint8_t pc[26];
    memset(pc, 0, sizeof(pc));
    pc[0] = 1;                                                  /* keep the frame interval */
    pc[2] = (uint8_t)format;
    pc[3] = (uint8_t)frame_index;
    pc[4] = 0x15; pc[5] = 0x16; pc[6] = 0x05;                   /* 333333 x 100 ns: 30 a second */
    int r = control(d, 0x21, 0x01, 1 << 8, (uint16_t)vs_if, sizeof(pc), pc);
    int r2 = control(d, 0xa1, 0x81, 1 << 8, (uint16_t)vs_if, sizeof(pc), pc);
    unsigned frame_size = le32(pc + 18), payload = le32(pc + 22);
    printf("uvc: probe %d %d: format %u frame %u, interval %u, frame size %u, payload size %u\n",
           r, r2, pc[2], pc[3], le32(pc + 4), frame_size, payload);
    if (frame_size != want || !payload) {
        printf("uvc: the camera offers a frame of %u bytes, not %u: giving up\n", frame_size, want);
        return;
    }

    /* the endpoint's queue head, the chain and its buffers */
    uint64_t qh_phys, qtd_phys, sb_phys;
    volatile struct qh *q = new_qh(&qh_phys);
    volatile struct qtd *qt = dma((EB_NQTD + 1) * 64, 64, &qtd_phys);
    uint8_t *sb = nsk_dma_alloc_cached(EB_NQTD * EB_QTD_BYTES, &sb_phys);
    if (!q || !qt || (void *)sb == MAP_FAILED || (sb_phys & 0xfff) || (sb_phys + EB_NQTD * EB_QTD_BYTES) >> 32) {
        printf("uvc: no memory for the stream (or not below 4 GB)\n");
        return;
    }
    memset(sb, 0, EB_NQTD * EB_QTD_BYTES);
    nsk_dma_sync(sb, EB_NQTD * EB_QTD_BYTES);
    unsigned placeholder = 0;
    static unsigned slot[EB_NQTD + 2];
    volatile struct qtd *first = (volatile struct qtd *)(volatile void *)qt;
    first->next = first->alt = 1;
    first->token = 0;                                           /* not active: the controller waits here */
    q->ep_char = (unsigned)d->addr | (ep & 15u) << 8 | 2u << 12 /* high speed */ | mps << 16 | 4u << 28;
    q->ep_caps = 1u << 30;
    q->token = 0;                                               /* not halted; data toggle 0 */
    q->alt = 1;
    q->next = (uint32_t)qtd_phys;
    qh_link(q, qh_phys);
    if (control(d, 0x21, 0x01, 2 << 8, (uint16_t)vs_if, sizeof(pc), pc)) {     /* commit: the camera starts */
        printf("uvc: commit failed\n");
        return;
    }

    pthread_t th;
    static struct served cam = { CAM_PORT, { 'Y', 'U', 'Y', '2' }, CAM_W, CAM_H, 0, 0 };
    memcpy(cam.magic, magic, 4);
    cam.bytes = want;
    if (pthread_create(&th, 0, l515_sender, &cam)) {
        printf("uvc: cannot start the sender thread\n");
        return;
    }

    uint8_t *frame = l515_frame;
    unsigned in_payload = 0, got = 0, frames = 0, payloads = 0, flags = 0, bad = 0, damaged = 0, fid = 2, said = 0;
    uint64_t start = ClockTime(), last_frame = start, total_bytes = 0;
    for (;;) {
        /* A chain for as many whole payloads as it holds: a payload that is
         * full ends on a packet boundary and the next follows without a
         * break, so a whole picture arrives in one go and the chain ends at
         * the short packet of its last payload. (A payload size that is not
         * a number of packets: one payload a chain.) */
        unsigned ask, n = 0;
        if (in_payload)
            ask = payload - in_payload;
        else if (payload % mps == 0 && payload <= EB_NQTD * EB_QTD_BYTES)
            ask = EB_NQTD * EB_QTD_BYTES / payload * payload;
        else
            ask = payload;
        ask = (ask + mps - 1) / mps * mps;                      /* whole packets: no babble */
        if (ask > EB_NQTD * EB_QTD_BYTES)
            ask = EB_NQTD * EB_QTD_BYTES;
        /* The queue always ends in a descriptor that is not active, the
         * placeholder: the controller waits at it, and a short packet sends
         * it there too. A new chain starts IN the placeholder, written last,
         * and ends in a new one, so the queue head itself is never written
         * while the controller may be using it. */
        unsigned free_slot = 0, last_slot = 0;
        n = (ask + EB_QTD_BYTES - 1) / EB_QTD_BYTES;
        for (unsigned i = 0; i <= n; i++) {                     /* slots: the placeholder, then free ones */
            if (i) {
                if (free_slot == placeholder)
                    free_slot++;
                slot[i] = free_slot++;
            } else {
                slot[0] = placeholder;
            }
        }
        last_slot = slot[n];                                    /* the next placeholder */
        EB_QTD(last_slot)->next = EB_QTD(last_slot)->alt = 1;
        EB_QTD(last_slot)->token = 0;
        for (unsigned i = n; i-- > 0; ) {
            unsigned len = i + 1 < n ? EB_QTD_BYTES : ask - i * EB_QTD_BYTES;
            uint32_t b = (uint32_t)sb_phys + i * EB_QTD_BYTES;
            volatile struct qtd *t = EB_QTD(slot[i]);
            for (unsigned k = 0; k < 5; k++) {
                t->buf[k] = b + k * 4096;
                t->buf_hi[k] = 0;
            }
            t->next = (uint32_t)qtd_phys + slot[i + 1] * 64;
            t->alt = (uint32_t)qtd_phys + last_slot * 64;       /* a short packet ends the chain */
            __asm__ volatile("dmb sy" ::: "memory");
            t->token = len << 16 | 1u << 8 /* in */ | 3u << 10 | 0x80;     /* slot[0], the old placeholder, last */
        }
        __asm__ volatile("dmb sy" ::: "memory");
        placeholder = last_slot;

        /* done: a descriptor that ended short or in an error, or the last one */
        unsigned done = 0, len = 0, error = 0;
        for (unsigned waited = 0; !done; waited++) {
            len = 0;
            for (unsigned i = 0; i < n; i++) {
                uint32_t tok = EB_QTD(slot[i])->token;
                if (tok & 0x80)
                    break;                                      /* still to be filled */
                unsigned asked = i + 1 < n ? EB_QTD_BYTES : ask - i * EB_QTD_BYTES;
                unsigned left = (tok >> 16) & 0x7fff;
                len += asked - left;
                if (tok & 0x7c)
                    error = tok & 0x7c;
                if (left || error || i + 1 == n) {
                    done = 1;
                    break;
                }
            }
            if (done)
                break;
            if (ClockTime() - last_frame > 5000000000ull && waited > 1000) {
                printf("uvc: no data for 5 s, giving up (%u pictures, %u payloads, %lu bytes; queue head token %08x)\n",
                       frames, payloads, (unsigned long)total_bytes, q->token);
                return;
            }
            usleep(250);
        }
        if (error) {
            printf("uvc: transfer error (token bits %02x)\n", error);
            if (++bad > 3 || (error & 0x40))
                break;
            in_payload = 0;
            continue;
        }
        nsk_dma_sync(sb, ask);                                  /* forget what the cache held of the buffers */
        total_bytes += len;
        for (unsigned at = 0; at < len || (!len && !at); ) {
            const uint8_t *p = sb + at;
            unsigned part = len - at, hl = 0;
            if (part > payload - in_payload)
                part = payload - in_payload;                    /* the rest belongs to the next payload */
            if (!in_payload && part >= 2) {                     /* a payload starts: its header */
                hl = p[0] > part ? part : p[0];
                flags = p[1];
                payloads++;
                if (fid != 2 && (flags & 1u) != fid && got) {   /* a new picture, and the last never ended */
                    damaged++;
                    got = 0;
                }
                fid = flags & 1u;
            }
            if (got + (part - hl) <= FRAME_MAX + CHUNK)
                memcpy(frame + got, p + hl, part - hl);
            got += part - hl;
            in_payload += part;
            at += part;
            if (in_payload < payload && !(at == len && len < ask))
                break;                                          /* the chain was full in the middle of a payload */
            in_payload = 0;                                     /* the payload is complete */
            if (flags & 2) {                                    /* and with it the picture */
                frames++;
                last_frame = ClockTime();
                if (got != want) {
                    damaged++;
                    if (damaged <= 3)
                        printf("uvc: a picture of %u bytes, not %u\n", got, want);
                } else if (want_frame) {                        /* the sender takes this one */
                    want_frame = 0;
                    out_frame = frame;
                    out_number = frames;
                    out_damaged = damaged;
                    out_time = last_frame;
                    frame = frame == l515_frame ? frame2 : l515_frame;
                    sem_post(&out_ready);
                }
                got = 0;
                flags = 0;
                unsigned sec = (unsigned)((last_frame - start) / 1000000000ull);
                if (sec >= said + 30 || frames == 1) {          /* a line now and then */
                    said = sec;
                    printf("uvc: %u pictures (%u damaged), %u payloads, %lu KiB in %u s\n",
                           frames, damaged, payloads, (unsigned long)(total_bytes / 1024), sec);
                }
            }
            if (!len)
                break;
        }
        nsk_dma_sync(sb, ask);                                  /* nothing of them in the cache while the device writes */
    }
    control(d, 0x02, 1, 0, (uint16_t)ep, 0, 0);                 /* CLEAR_FEATURE(halt): how a bulk stream is stopped */
}

/* ---- a UVC camera that streams over a bulk endpoint (xHCI) ---- */

/* Many USB 2 cameras (here an Arducam, 0c40:0454) offer their pictures on a
 * bulk endpoint, as the L515 does, and not on an isochronous one. Then the
 * xHCI bulk code above is all that is needed: probe and commit (UVC 1.0: 26
 * bytes) for YUY2 640 x 480, and the endpoint delivers payloads, each a
 * header (its length; flags: bit 0 toggles per frame, bit 1 ends a frame)
 * and picture bytes, each ended by a short packet. The pictures go to TCP
 * port 5151 for tools/uvcview.py, as from the EHCI camera. */
static void uvc_bulk_capture(struct dev *d)
{
    static uint8_t cfg[4096];
    unsigned vs_if = 0, ep = 0, mps = 0, total;
    if (get_descriptor(d, 2, 0, 0, cfg, 9) || (total = le16(cfg + 2)) > sizeof(cfg) ||
        get_descriptor(d, 2, 0, 0, cfg, (uint16_t)total))
        return;
    int in_vs = 0;
    for (unsigned at = 9; at + 2 <= total && !ep; at += cfg[at]) {
        const uint8_t *p = cfg + at;
        if (p[0] < 2 || at + p[0] > total)
            break;
        if (p[1] == 4 && p[0] >= 9) {
            in_vs = p[5] == 0x0e && p[6] == 2;                  /* video, streaming */
            if (in_vs)
                vs_if = p[2];
        } else if (p[1] == 5 && p[0] >= 7 && in_vs && (p[3] & 3) == 2 && (p[2] & 0x80)) {
            ep = p[2];
            mps = le16(p + 4) & 0x7ff;
        }
    }
    if (!ep) {
        printf("uvc: no video stream on a bulk endpoint in this device\n");
        return;
    }
    unsigned dci = 2 * (ep & 15) + 1;
    printf("uvc: stream interface %u, bulk endpoint %02x, max packet %u\n", vs_if, ep, mps);
    if (control(d, 0x00, 9, 1, 0, 0, 0)) {                      /* SET_CONFIGURATION 1 */
        printf("uvc: SET_CONFIGURATION failed\n");
        return;
    }
    if (add_bulk(d, ep, mps, 1))
        return;

    uint8_t pc[26];
    memset(pc, 0, sizeof(pc));
    int r = control(d, 0xa1, 0x81, 1 << 8, (uint16_t)vs_if, sizeof(pc), pc);  /* GET_CUR(probe) */
    pc[0] = 1; pc[1] = 0;                                       /* keep the frame interval */
    pc[2] = 1;                                                  /* format 1: YUY2 */
    pc[3] = 1;                                                  /* frame 1: 640 x 480 */
    pc[4] = 0x15; pc[5] = 0x16; pc[6] = 0x05; pc[7] = 0;        /* 333333 x 100 ns: 30 a second */
    int r2 = control(d, 0x21, 0x01, 1 << 8, (uint16_t)vs_if, sizeof(pc), pc);
    int r3 = control(d, 0xa1, 0x81, 1 << 8, (uint16_t)vs_if, sizeof(pc), pc);
    unsigned frame_size = le32(pc + 18), payload = le32(pc + 22);
    printf("uvc: probe %d %d %d: format %u frame %u, interval %u, frame size %u, payload size %u\n",
           r, r2, r3, pc[2], pc[3], le32(pc + 4), frame_size, payload);
    if (frame_size != CAM_W * CAM_H * 2) {
        printf("uvc: not %u x %u YUY2: giving up\n", CAM_W, CAM_H);
        return;
    }
    if (control(d, 0x21, 0x01, 2 << 8, (uint16_t)vs_if, sizeof(pc), pc)) {   /* SET_CUR(commit) */
        printf("uvc: commit failed\n");
        return;
    }

    /* a ring kept full of buffers, as for the L515 */
    #define UNBUF 48                                            /* an interrupt brings a dozen payloads at once */
    uint64_t sb_phys;
    uint8_t *sb = nsk_dma_alloc_cached((UNBUF + 1) * CHUNK, &sb_phys);
    if ((void *)sb == MAP_FAILED) {
        printf("uvc: no memory for the stream buffers\n");
        return;
    }
    memset(sb, 0, (UNBUF + 1) * CHUNK);
    nsk_dma_sync(sb, (UNBUF + 1) * CHUNK);
    sb_phys += bus_offset;
    size_t skip = (CHUNK - (sb_phys & (CHUNK - 1))) & (CHUNK - 1);
    sb += skip;
    sb_phys += skip;
    struct ring *sr = &d->ring[dci];
    static int slot_buf[NTRB];
    for (int i = 0; i < UNBUF; i++) {
        slot_buf[sr->enq] = i;
        ring_put(sr, sb_phys + (uint64_t)i * CHUNK, CHUNK, TRB_NORMAL << 10 | 1u << 2 | 1u << 5);
    }
    wr32(dbell, d->slot * 4, dci);

    pthread_t th;
    static const struct served cam = { CAM_PORT, { 'Y', 'U', 'Y', '2' }, CAM_W, CAM_H, CAM_W * CAM_H * 2, 0 };
    if (pthread_create(&th, 0, l515_sender, (void *)&cam)) {
        printf("uvc: cannot start the sender thread\n");
        return;
    }

    uint8_t *frame = l515_frame;
    unsigned in_payload = 0, got = 0, frames = 0, payloads = 0, flags = 0, bad = 0, damaged = 0, idle = 0;
    unsigned fid = 2, said = 0;
    uint64_t start = ClockTime(), last_frame = start, total_bytes = 0;
    for (;;) {
        struct event e;
        if (!event_get(&e)) {
            events_wait(0);
            if (((++idle & 0xfffff) == 0 || irq_chid >= 0) && ClockTime() - last_frame > 5000000000ull) {
                printf("uvc: no picture for 5 s, giving up (%u payloads, %lu bytes, endpoint state %u)\n",
                       payloads, (unsigned long)total_bytes, (unsigned)(ctx(d->out, dci)[0] & 7));
                break;
            }
            continue;
        }
        if (((e.control >> 10) & 0x3f) != TRB_EV_TRANSFER || ((e.control >> 16) & 0x1f) != dci)
            continue;
        unsigned cc = e.status >> 24;
        unsigned at = (unsigned)((e.param - sr->phys) / sizeof(struct trb));
        if (at >= NTRB || (cc != 1 && cc != 13)) {
            printf("uvc: transfer error %u\n", cc);
            if (++bad > 3)
                break;
            continue;
        }
        int b = slot_buf[at];
        const uint8_t *p = sb + (size_t)b * CHUNK;
        unsigned len = CHUNK - (e.status & 0xffffff);
        nsk_dma_sync(p, CHUNK);                                 /* forget what the cache held of this buffer */
        total_bytes += len;
        unsigned hl = 0;
        if (!in_payload && len >= 2) {                          /* a payload starts: its header */
            hl = p[0] > len ? len : p[0];
            flags = p[1];
            payloads++;
            if (fid != 2 && (flags & 1u) != fid && got) {       /* a new picture, and the last never ended */
                damaged++;
                got = 0;
            }
            fid = flags & 1u;
        }
        if (got + (len - hl) <= FRAME_MAX + CHUNK)
            memcpy(frame + got, p + hl, len - hl);
        got += len - hl;
        in_payload += len;
        if (cc == 13 || (payload && in_payload >= payload) || len == 0) {
            in_payload = 0;                                     /* the payload is complete */
            if (flags & 2) {                                    /* and with it the picture */
                frames++;
                last_frame = ClockTime();
                if (got != CAM_W * CAM_H * 2) {
                    damaged++;
                } else if (want_frame) {                        /* the sender takes this one */
                    want_frame = 0;
                    out_frame = frame;
                    out_number = frames;
                    out_damaged = damaged;
                    out_time = last_frame;
                    frame = frame == l515_frame ? frame2 : l515_frame;
                    sem_post(&out_ready);
                }
                got = 0;
                unsigned sec = (unsigned)((last_frame - start) / 1000000000ull);
                if (sec >= said + 5 || frames == 1) {           /* a line now and then */
                    said = sec;
                    printf("uvc: %u pictures (%u damaged), %u payloads, %lu KiB in %u s; %lu interrupts\n",
                           frames, damaged, payloads, (unsigned long)(total_bytes / 1024), sec, irq_count);
                }
            }
        }
        nsk_dma_sync(p, CHUNK);                                 /* nothing of it in the cache while the device writes */
        slot_buf[sr->enq] = b;
        ring_put(sr, sb_phys + (uint64_t)b * CHUNK, CHUNK, TRB_NORMAL << 10 | 1u << 2 | 1u << 5);
        wr32(dbell, d->slot * 4, dci);
    }
    control(d, 0x02, 1, 0, (uint16_t)ep, 0, 0);                 /* CLEAR_FEATURE(halt): how a bulk stream is stopped */
}

/* Pi 5: power on RP1's USB ports and find where RAM is as RP1 sees it */
static int rp1_usb_setup(uint64_t base)
{
    uint64_t rp1 = base & ~(RP1_SIZE - 1);
    volatile uint32_t *io = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, rp1 + RP1_IO_BANK2);
    volatile uint32_t *pads = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, rp1 + RP1_PADS_BANK2);
    volatile uint32_t *rc = mmap_device_memory(0, 0x10000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, PCIE2_BASE);
    if ((void *)io == MAP_FAILED || (void *)pads == MAP_FAILED || (void *)rc == MAP_FAILED) {
        printf("devusb: cannot map RP1's GPIO or the PCIe controller\n");
        return -1;
    }
    /* GPIO42 (bank 2 pin 8): alt2, VBUS_EN, no pull; GPIO43 (pin 9): alt2,
     * the over-current input, pull-up. CTRL at ((pin*2)+1)*4, FUNCSEL in
     * bits 4:0; the pad at 4 + pin*4: OD bit 7, IE bit 6, PUE bit 3, PDE bit 2. */
    static const struct { unsigned pin; uint32_t pull; } p[] = { { 8, 0 }, { 9, 1u << 3 } };
    for (unsigned i = 0; i < 2; i++) {
        unsigned c = (p[i].pin * 2 + 1), q = 1 + p[i].pin;
        io[c] = (io[c] & ~0x1fu) | 2;
        pads[q] = (pads[q] & ~(1u << 7 | 1u << 3 | 1u << 2)) | 1u << 6 | p[i].pull;
    }
    uint64_t bar = (uint64_t)rc[(RC_BAR2_CONFIG + 4) / 4] << 32 | rc[RC_BAR2_CONFIG / 4];
    bus_offset = bar & 0x1f ? bar & ~0xfffUL : 0;               /* a size code of 0: window off */
    printf("devusb: RP1 at %lx: USB port power on, RAM at bus address +%lx\n",
           (unsigned long)rp1, (unsigned long)bus_offset);
    return 0;
}

/* ---- Raspberry Pi 4: the PCIe bridge in front of the xHCI controller ----
 * Register names and the order of the steps are those of Linux's and
 * U-Boot's pcie-brcmstb drivers. */
#define RC_CFG_VENDOR_SPEC1     0x0188
#define RC_CFG_PRIV1_ID_VAL3    0x043c
#define MISC_MISC_CTRL          0x4008
#define MISC_MEM_WIN0_LO        0x400c
#define MISC_MEM_WIN0_HI        0x4010
#define MISC_RC_BAR1_LO         0x402c
#define MISC_RC_BAR2_LO         0x4034
#define MISC_RC_BAR2_HI         0x4038
#define MISC_RC_BAR3_LO         0x403c
#define MISC_PCIE_STATUS        0x4068
#define MISC_WIN0_BASE_LIMIT    0x4070
#define MISC_WIN0_BASE_HI       0x4080
#define MISC_WIN0_LIMIT_HI      0x4084
#define MISC_HARD_DEBUG         0x4204
#define MSI_INTR2_CLR           0x4508
#define MSI_INTR2_MASK_SET      0x4510
#define EXT_CFG_DATA            0x8000
#define EXT_CFG_INDEX           0x9000
#define RGR1_SW_INIT_1          0x9210

static volatile uint8_t *rc4;

/* Configuration space of the one device behind the bridge: bus 1, device 0. */
static uint32_t pi4_cfg_rd(unsigned reg)
{
    wr32(rc4, EXT_CFG_INDEX, 1u << 20);
    return rd32(rc4, EXT_CFG_DATA + (reg & ~3u));
}

static void pi4_cfg_wr(unsigned reg, uint32_t v)
{
    wr32(rc4, EXT_CFG_INDEX, 1u << 20);
    wr32(rc4, EXT_CFG_DATA + (reg & ~3u), v);
}

static int pi4_link_up(void)
{
    return (rd32(rc4, MISC_PCIE_STATUS) & 0x30) == 0x30;        /* data link active, PHY link up */
}

/* Is the bridge set up as we set it, with the VL805 answering at its BAR? */
static int pi4_ready(void)
{
    if (!pi4_link_up() || rd32(rc4, MISC_MEM_WIN0_LO) != (uint32_t)PI4_PCI_MEM ||
        rd32(rc4, MISC_RC_BAR2_HI) != (uint32_t)(PI4_BUS_OFFSET >> 32) || rd32(rc4, 0x18) != 0x00010100)
        return 0;
    return pi4_cfg_rd(0) == 0x34831106 && (pi4_cfg_rd(0x10) & ~0xfu) == (uint32_t)PI4_PCI_MEM && (pi4_cfg_rd(4) & 6) == 6;
}

static int pi4_pcie_setup(void)
{
    rc4 = mmap_device_memory(0, 0x10000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, PI4_PCIE);
    if ((void *)rc4 == MAP_FAILED) {
        printf("devusb: cannot map the PCIe bridge\n");
        return -1;
    }
    bus_offset = PI4_BUS_OFFSET;
    if (pi4_ready()) {                                          /* a second start: leave the link alone */
        printf("devusb: Pi 4 PCIe bridge is up already, VL805 at %lx\n", (unsigned long)PI4_XHCI);
        return 0;
    }
    printf("devusb: Pi 4 PCIe bridge: status %08x, reset %08x; setting it up\n", rd32(rc4, MISC_PCIE_STATUS),
           rd32(rc4, RGR1_SW_INIT_1));

    /* the bridge in reset, PERST# to the VL805 asserted; then the bridge out of reset, its SerDes on */
    wr32(rc4, RGR1_SW_INIT_1, rd32(rc4, RGR1_SW_INIT_1) | 3);
    usleep(1000);
    wr32(rc4, RGR1_SW_INIT_1, rd32(rc4, RGR1_SW_INIT_1) & ~2u);
    wr32(rc4, MISC_HARD_DEBUG, rd32(rc4, MISC_HARD_DEBUG) & ~(1u << 27));
    usleep(1000);

    /* SCB access on, unsupported requests read as all ones, burst size 128 */
    wr32(rc4, MISC_MISC_CTRL, (rd32(rc4, MISC_MISC_CTRL) & ~0x00300000u) | 1u << 12 | 1u << 13);
    /* PCI to RAM (what the VL805 reads and writes): 4 GiB at PI4_BUS_OFFSET. Size code: log2(size) - 15 */
    wr32(rc4, MISC_RC_BAR2_LO, (uint32_t)PI4_BUS_OFFSET | 17);
    wr32(rc4, MISC_RC_BAR2_HI, (uint32_t)(PI4_BUS_OFFSET >> 32));
    wr32(rc4, MISC_MISC_CTRL, (rd32(rc4, MISC_MISC_CTRL) & ~0xf8000000u) | 17u << 27);
    wr32(rc4, MISC_RC_BAR1_LO, rd32(rc4, MISC_RC_BAR1_LO) & ~0x1fu);    /* the other two inbound windows off */
    wr32(rc4, MISC_RC_BAR3_LO, rd32(rc4, MISC_RC_BAR3_LO) & ~0x1fu);
    wr32(rc4, MSI_INTR2_MASK_SET, 0xffffffffu);                 /* no MSIs: the VL805 uses INTA */
    wr32(rc4, MSI_INTR2_CLR, 0xffffffffu);

    wr32(rc4, RGR1_SW_INIT_1, rd32(rc4, RGR1_SW_INIT_1) & ~1u); /* PERST# released: the link trains */
    for (int i = 0; i < 200 && !pi4_link_up(); i++)
        usleep(1000);
    if (!pi4_link_up()) {
        printf("devusb: PCIe link did not come up (status %08x)\n", rd32(rc4, MISC_PCIE_STATUS));
        return -1;
    }

    /* CPU to PCI memory: PI4_XHCI is PI4_PCI_MEM on the bus. Base and limit in MiB, 12 low bits and 8 high ones */
    const uint64_t base_mb = PI4_XHCI >> 20, limit_mb = (PI4_XHCI + PI4_WIN_SIZE - 1) >> 20;
    wr32(rc4, MISC_MEM_WIN0_LO, (uint32_t)PI4_PCI_MEM);
    wr32(rc4, MISC_MEM_WIN0_HI, 0);
    wr32(rc4, MISC_WIN0_BASE_LIMIT, (uint32_t)(limit_mb & 0xfff) << 20 | (uint32_t)(base_mb & 0xfff) << 4);
    wr32(rc4, MISC_WIN0_BASE_HI, (rd32(rc4, MISC_WIN0_BASE_HI) & ~0xffu) | (uint32_t)(base_mb >> 12));
    wr32(rc4, MISC_WIN0_LIMIT_HI, (rd32(rc4, MISC_WIN0_LIMIT_HI) & ~0xffu) | (uint32_t)(limit_mb >> 12));

    wr32(rc4, RC_CFG_PRIV1_ID_VAL3, (rd32(rc4, RC_CFG_PRIV1_ID_VAL3) & ~0xffffffu) | 0x060400);  /* a PCI-PCI bridge */
    wr32(rc4, RC_CFG_VENDOR_SPEC1, rd32(rc4, RC_CFG_VENDOR_SPEC1) & ~0xcu);                      /* little endian */
    wr32(rc4, MISC_HARD_DEBUG, rd32(rc4, MISC_HARD_DEBUG) | 2);                                  /* CLKREQ# */

    /* the bridge's own configuration: bus 1 behind it, the memory window, memory and bus master on */
    wr32(rc4, 0x18, 0x00010100);
    wr32(rc4, 0x20, (uint32_t)((PI4_PCI_MEM + PI4_WIN_SIZE - 1) >> 16 & 0xfff0) << 16 | (uint32_t)(PI4_PCI_MEM >> 16 & 0xfff0));
    wr32(rc4, 0x04, rd32(rc4, 0x04) | 6);
    usleep(100000);                                             /* a device may take this long after its reset */

    uint32_t id = pi4_cfg_rd(0);
    if (id != 0x34831106) {
        printf("devusb: no VL805 behind the bridge (id %08x)\n", id);
        return -1;
    }
    pi4_cfg_wr(0x10, (uint32_t)PI4_PCI_MEM);                    /* BAR0, 64 bits */
    pi4_cfg_wr(0x14, 0);
    pi4_cfg_wr(0x04, (pi4_cfg_rd(0x04) & ~(1u << 10)) | 6);     /* memory, bus master, INTx not disabled */

    /* Boards without an EEPROM for the VL805 lost its firmware with the
     * reset: the VideoCore loads it again when told (as Linux and U-Boot do). */
    int fd = open("/dev/board", O_WRONLY);
    long r = fd < 0 ? -1 : write(fd, "xhci-reset", 10);
    if (fd >= 0)
        close(fd);
    usleep(200000);
    printf("devusb: Pi 4 PCIe link up, VL805 %08x at %lx, firmware %08x%s\n", id, (unsigned long)PI4_XHCI,
           pi4_cfg_rd(0x50), r < 0 ? " (board: no xhci-reset)" : "");
    return 0;
}

static int xhci_start(uint64_t base);

int main(void)
{
    webcam = __nsk_arg[1] == 4 ? 1 : __nsk_arg[1] == 6 ? 2 : 0;
    bulkcam = __nsk_arg[1] == 5;
    ehci_mode = __nsk_arg[1] == 1 || webcam;
    stream = __nsk_arg[1] == 3;
    capture = __nsk_arg[1] == 2 || stream;
    uint64_t base = (uint64_t)__nsk_arg[0] ? (uint64_t)__nsk_arg[0] : ehci_mode ? EHCI_BASE : DEFAULT_BASE;
    if (ehci_mode)
        return ehci_main(base);
    if (xhci_start(base))
        return 1;
    xhci_ports();
    xhci_irq_off();
    wr32(op, USBCMD, rd32(op, USBCMD) & ~CMD_RUN);              /* not to leave it using our memory */
    printf("devusb: done\n");
    return 0;
}

/* Bring the xHCI controller at `base` up, with its interrupt if it has one
 * we know. The ports are not looked at yet (xhci_ports). */
static int xhci_start(uint64_t base)
{
    if (base >= RP1_MIN && rp1_usb_setup(base))
        return 1;
    if (base == PI4_XHCI && pi4_pcie_setup())
        return 1;
    cap = mmap_device_memory(0, 0x10000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base);
    if ((void *)cap == MAP_FAILED) {
        printf("devusb: cannot map %lx\n", (unsigned long)base);
        return 1;
    }
    uint32_t caplen = *(volatile uint8_t *)(cap + CAPLENGTH);
    uint32_t hcs1 = rd32(cap, HCSPARAMS1), hcs2 = rd32(cap, HCSPARAMS2), hcc = rd32(cap, HCCPARAMS1);
    if (caplen < 0x10 || caplen > 0x100 || (hcs1 >> 24) == 0) {
        printf("devusb: nothing like an xHCI at %lx (CAPLENGTH %x, HCSPARAMS1 %08x)\n",
               (unsigned long)base, caplen, hcs1);
        return 1;
    }
    op = cap + caplen;
    rt = cap + (rd32(cap, RTSOFF) & ~0x1fu);
    dbell = cap + (rd32(cap, DBOFF) & ~3u);
    max_slots = hcs1 & 0xff;
    max_ports = hcs1 >> 24;
    csz = (hcc & 4) ? 64 : 32;
    printf("devusb: xHCI %x.%02x at %lx: %u ports, %u slots, %u-byte contexts, 64-bit %s\n",
           *(volatile uint16_t *)(cap + 2) >> 8, *(volatile uint16_t *)(cap + 2) & 0xff,
           (unsigned long)base, max_ports, max_slots, csz, (hcc & 1) ? "yes" : "no");

    /* stop, reset */
    wr32(op, USBCMD, rd32(op, USBCMD) & ~CMD_RUN);
    for (int i = 0; i < 200 && !(rd32(op, USBSTS) & STS_HALTED); i++)
        usleep(1000);
    wr32(op, USBCMD, CMD_RESET);
    for (int i = 0; i < 500 && (rd32(op, USBCMD) & CMD_RESET); i++)
        usleep(1000);
    for (int i = 0; i < 500 && (rd32(op, USBSTS) & STS_NOTREADY); i++)
        usleep(1000);
    if (rd32(op, USBCMD) & CMD_RESET) {
        printf("devusb: controller reset did not finish\n");
        return 1;
    }

    pool_size = 1024 * 1024;
    pool = nsk_dma_alloc(pool_size, &pool_phys);
    if ((void *)pool == MAP_FAILED) {
        printf("devusb: no DMA memory (%d)\n", errno);
        return 1;
    }
    pool_phys += bus_offset;                                    /* from here on: bus addresses */
    if (max_slots > MAX_SLOTS)
        max_slots = MAX_SLOTS;
    dcbaa = dma(256 * 8, 64, &dcbaa_phys);
    dbuf = dma(4096, 64, &dbuf_phys);
    if (ring_init(&cmd_ring) || ring_init(&ev_ring))
        return 1;
    ev_ring.trb[NTRB - 1].control = 0;                         /* the event ring has no link TRB */

    unsigned scratch = (hcs2 >> 27 & 0x1f) | (hcs2 >> 21 & 0x1f) << 5;
    if (scratch) {
        uint64_t sp_phys;
        uint64_t *sp = dma(scratch * 8, 64, &sp_phys);
        for (unsigned i = 0; i < scratch && sp; i++) {
            uint64_t p;
            if (!dma(4096, 4096, &p))
                return 1;
            sp[i] = p;
        }
        dcbaa[0] = sp_phys;
    }

    wr32(op, CONFIG, max_slots);
    wr64(op, DCBAAP, dcbaa_phys);
    wr64(op, CRCR, cmd_ring.phys | 1);
    uint64_t erst_phys;
    uint64_t *erst = dma(16, 64, &erst_phys);
    erst[0] = ev_ring.phys;
    erst[1] = NTRB;
    wr32(rt, IR0 + ERSTSZ, 1);
    wr64(rt, IR0 + ERDP, ev_ring.phys);
    wr64(rt, IR0 + ERSTBA, erst_phys);
    wr32(op, USBCMD, CMD_RUN);
    for (int i = 0; i < 100 && (rd32(op, USBSTS) & STS_HALTED); i++)
        usleep(1000);
    if (rd32(op, USBSTS) & STS_HALTED) {
        printf("devusb: controller does not run (USBSTS %08x)\n", rd32(op, USBSTS));
        return 1;
    }

    /* The controller's interrupt: in RP1 by its place there; on the ROCK 5B
     * from Linux's rk3588-base.dtsi (GIC_SPI 220, 221 and 222 for the hosts
     * at fc000000, fc400000 and fcd00000). Any other base: polled. */
    if (base == PI4_XHCI)
        xhci_irq_setup(PI4_XHCI_IRQ, -1);
    else if (base >= RP1_MIN)
        xhci_irq_setup(0, (base & (RP1_SIZE - 1)) == 0x200000 ? RP1_IRQ_USB0 :
                          (base & (RP1_SIZE - 1)) == 0x300000 ? RP1_IRQ_USB1 : -1);
    else
        xhci_irq_setup(base == 0xfc000000UL ? 32 + 220 : base == 0xfc400000UL ? 32 + 221 :
                       base == 0xfcd00000UL ? 32 + 222 : 0, -1);
    return 0;
}
