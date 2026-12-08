/*
 * Realtek RTL8125(B) Ethernet, polled, one descriptor ring each way.
 * Written from the register layout and start-up order of U-Boot's
 * rtl8169.c, which drives the same chip.
 *
 * Like the Pi 5's RP1, the chip sits behind PCIe and NSK does not bring the
 * link up: U-Boot does ("pci enum", which boot.scr runs), and it also
 * assigns the BARs and turns on memory space and bus mastering. The driver
 * is given the CPU address of BAR2. On the board seen, U-Boot put it at PCI
 * address 0x40100000, in the 64-bit window that the controller
 * (pcie@fe190000) shows to the CPU at 0xa_0000_0000: 0xa_0010_0000. DMA
 * addresses are plain physical addresses (the controller's inbound window
 * passes RAM through below 4 GiB).
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>
#include "rtl8125.h"

#define MAC0            0x00
#define MAR0            0x08
#define TXDESC_LO       0x20
#define TXDESC_HI       0x24
#define CHIPCMD         0x37
#define  CMD_RESET      0x10
#define  CMD_RXEN       0x08
#define  CMD_TXEN       0x04
#define INTRMASK        0x38
#define INTRSTATUS      0x3c
#define TXCONFIG        0x40
#define RXCONFIG        0x44
#define CFG9346         0x50
#define PHYSTATUS       0x6c
#define  PHY_FULL       0x01
#define  PHY_LINK       0x02
#define  PHY_100        0x08
#define  PHY_1000       0x10
#define  PHY_2500       0x400
#define TXPOLL          0x90
#define RXMAXSIZE       0xda
#define RXDESC_LO       0xe4
#define RXDESC_HI       0xe8

#define OWN             0x80000000u
#define EOR             0x40000000u
#define FS              0x20000000u
#define LS              0x10000000u
#define RX_ERR          0x00200000u     /* RES */

#define NRX             64
#define NTX             64
#define BUF_SIZE        2048
#define MAX_FRAME       1518

struct desc { uint32_t status, vlan, addr, addr_hi; };

static volatile uint8_t *reg;
static volatile struct desc *rxd, *txd;
static uint8_t *rx_buf, *tx_buf;
static unsigned rx_slot, tx_slot;

static inline uint32_t rd32(uint32_t o) { return *(volatile uint32_t *)(reg + o); }
static inline void wr32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(reg + o) = v; }
static inline uint8_t rd8(uint32_t o) { return reg[o]; }
static inline void wr8(uint32_t o, uint8_t v) { reg[o] = v; }
static inline void wr16(uint32_t o, uint16_t v) { *(volatile uint16_t *)(reg + o) = v; }
static inline uint16_t rd16(uint32_t o) { return *(volatile uint16_t *)(reg + o); }

static uint64_t ring_phys, rx_phys, tx_phys;
static uint8_t my_mac[6];
static unsigned rx_frames, tx_frames, tx_full, tx_full_run, rx_bad, quiet_ticks, resets, resyncs, overruns;

/* Reset the chip and set up both rings. At first start it also reads the
 * MAC address; later (a recovery) it writes the same address back. */
static int hw_start(int first)
{
    wr8(CHIPCMD, CMD_RESET);
    int i;
    for (i = 0; i < 1000 && (rd8(CHIPCMD) & CMD_RESET); i++)
        usleep(10);
    uint32_t tc = rd32(TXCONFIG);
    if (first) {
        unsigned xid = (((tc & 0x7c000000) + ((tc & 0x00800000) << 2)) >> 24) & 0xff;
        printf("rtl8125: TxConfig %08x (chip version %02x)\n", tc, xid);
    }
    if (tc == 0xffffffffu || i == 1000)
        return -ENOENT;

    if (first) {
        for (int k = 0; k < 6; k++)
            my_mac[k] = rd8(MAC0 + k);
        if (!(my_mac[0] | my_mac[1] | my_mac[2] | my_mac[3] | my_mac[4] | my_mac[5]) || (my_mac[0] & 1)) {
            static const uint8_t fallback[6] = { 0x02, 0x4e, 0x53, 0x4b, 0x00, 0x06 };
            memcpy(my_mac, fallback, 6);
            wr8(CFG9346, 0xc0);
            for (int k = 0; k < 6; k++)
                wr8(MAC0 + k, my_mac[k]);
            wr8(CFG9346, 0x00);
        }
    }

    for (unsigned k = 0; k < NRX; k++) {
        uint64_t b = rx_phys + (uint64_t)k * BUF_SIZE;
        rxd[k].vlan = 0;
        rxd[k].addr = (uint32_t)b;
        rxd[k].addr_hi = (uint32_t)(b >> 32);
        rxd[k].status = OWN | (k == NRX - 1 ? EOR : 0) | BUF_SIZE;
    }
    for (unsigned k = 0; k < NTX; k++) {
        uint64_t b = tx_phys + (uint64_t)k * BUF_SIZE;
        txd[k].vlan = 0;
        txd[k].addr = (uint32_t)b;
        txd[k].addr_hi = (uint32_t)(b >> 32);
        txd[k].status = k == NTX - 1 ? EOR : 0;
    }
    rx_slot = tx_slot = 0;
    __asm__ volatile("dmb sy" ::: "memory");

    wr16(INTRMASK, 0);                          /* polled */
    wr16(INTRSTATUS, 0xffff);
    wr8(CFG9346, 0xc0);
    if (!first)
        for (int k = 0; k < 6; k++)
            wr8(MAC0 + k, my_mac[k]);
    wr16(RXMAXSIZE, 0x0800);
    wr32(RXCONFIG, (7u << 13) | (7u << 8) | 0x0e |       /* FIFO, DMA burst; broadcast+multicast+mine */
                   (rd32(RXCONFIG) & 0xff7e1880u));
    wr32(TXCONFIG, (7u << 8) | (3u << 24));
    wr32(TXDESC_LO, (uint32_t)(ring_phys + NRX * sizeof(struct desc)));
    wr32(TXDESC_HI, (uint32_t)((ring_phys + NRX * sizeof(struct desc)) >> 32));
    wr32(RXDESC_LO, (uint32_t)ring_phys);
    wr32(RXDESC_HI, (uint32_t)(ring_phys >> 32));
    wr8(CHIPCMD, CMD_TXEN | CMD_RXEN);
    wr8(CFG9346, 0x00);
    wr32(MAR0, 0xffffffffu);                    /* every multicast frame: the stack filters */
    wr32(MAR0 + 4, 0xffffffffu);
    return 0;
}

int rtl8125_init(uint64_t bar, uint8_t mac[6])
{
    reg = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, bar);
    volatile struct desc *rings = nsk_dma_alloc((NRX + NTX) * sizeof(struct desc) + 256, &ring_phys);
    rx_buf = nsk_dma_alloc(NRX * BUF_SIZE, &rx_phys);
    tx_buf = nsk_dma_alloc(NTX * BUF_SIZE, &tx_phys);
    if ((void *)reg == MAP_FAILED || (void *)rings == MAP_FAILED ||
        rx_buf == MAP_FAILED || tx_buf == MAP_FAILED)
        return -errno;
    /* descriptor rings must be 256-byte aligned */
    uint64_t skew = (256 - (ring_phys & 255)) & 255;
    rings = (volatile struct desc *)((uint8_t *)rings + skew);
    ring_phys += skew;
    rxd = rings;
    txd = rings + NRX;

    int r = hw_start(1);
    if (r == 0)
        memcpy(mac, my_mac, 6);
    return r;
}

/* Called once a second. A receiver that hears nothing at all for a long
 * time on a live network has probably stopped: say what the chip reports,
 * then reset it and start again. */
void rtl8125_tick(void)
{
    static unsigned last_rx;
    if (rx_frames != last_rx) {
        last_rx = rx_frames;
        quiet_ticks = 0;
    } else {
        quiet_ticks++;
    }
    uint16_t isr = rd16(INTRSTATUS);
    wr16(INTRSTATUS, isr);                      /* write 1 to clear: the next look is news */
    if (isr & 0x50) {                           /* no free descriptor, or the FIFO ran over */
        if (overruns++ < 8)
            printf("rtl8125: receiver overrun (ISR %04x), %u frames so far\n", isr, rx_frames);
    }
    if (quiet_ticks < 10 && tx_full_run < 20)
        return;
    printf("rtl8125: %s: ISR %04x CMD %02x PHY %04x RXCFG %08x rx slot %u tx slot %u desc %08x "
           "rx %u tx %u txfull %u bad %u resyncs %u overruns %u resets %u: resetting\n",
           tx_full_run >= 20 ? "transmitter stuck" : "no frames for 10 s",
           isr, rd8(CHIPCMD), rd16(PHYSTATUS), rd32(RXCONFIG), rx_slot,
           tx_slot, txd[tx_slot].status, rx_frames, tx_frames, tx_full, rx_bad, resyncs, overruns, resets);
    printf("rtl8125: rx descriptors:");
    for (unsigned k = 0; k < NRX; k++)
        if (!(rxd[k].status & OWN) || k == rx_slot)
            printf(" %u:%08x", k, rxd[k].status);
    printf("\n");
    resets++;
    quiet_ticks = 0;
    tx_full_run = 0;
    hw_start(0);
}

int rtl8125_link(int *speed)
{
    uint8_t st = rd8(PHYSTATUS);
    if (!(st & PHY_LINK))
        return 0;
    uint32_t st16 = rd16(PHYSTATUS);
    *speed = (st16 & PHY_2500) ? 2500 : (st & PHY_1000) ? 1000 : (st & PHY_100) ? 100 : 10;
    return 1;
}

int rtl8125_send(const void *frame, size_t len)
{
    volatile struct desc *d = &txd[tx_slot];
    for (int i = 0; i < 2000 && (d->status & OWN); i++)        /* a burst: the chip sends a frame in 12 us */
        __asm__ volatile("yield");
    if (d->status & OWN) {
        tx_full++;
        tx_full_run++;
        return -EAGAIN;
    }
    tx_full_run = 0;
    if (len > MAX_FRAME)
        return -EINVAL;
    uint8_t *buf = tx_buf + tx_slot * BUF_SIZE;
    memcpy(buf, frame, len);
    if (len < 60) {
        memset(buf + len, 0, 60 - len);
        len = 60;
    }
    d->vlan = 0;
    __asm__ volatile("dmb sy" ::: "memory");
    d->status = OWN | FS | LS | (tx_slot == NTX - 1 ? EOR : 0) | (uint32_t)len;
    tx_slot = (tx_slot + 1) % NTX;
    tx_frames++;
    __asm__ volatile("dmb sy" ::: "memory");
    wr8(TXPOLL, 0x01);
    return 0;
}

size_t rtl8125_recv(void *out)
{
    for (;;) {
        volatile struct desc *d = &rxd[rx_slot];
        uint32_t st = d->status;
        if (st & OWN) {
            /* Nothing here. If the chip has filled a descriptor further on,
             * it and we no longer agree on the place: go to where it is. */
            unsigned k;
            for (k = 1; k < NRX && (rxd[(rx_slot + k) % NRX].status & OWN); k++)
                ;
            if (k == NRX)
                return 0;
            if (resyncs++ < 8)
                printf("rtl8125: receive ring out of step: at %u, the chip at %u\n",
                       rx_slot, (rx_slot + k) % NRX);
            rx_slot = (rx_slot + k) % NRX;
            continue;
        }
        size_t len = st & 0x3fff;               /* includes the 4-byte CRC */
        int good = (st & FS) && (st & LS) && !(st & RX_ERR) && len > 4 && len - 4 <= MAX_FRAME;
        if (good) {
            len -= 4;
            memcpy(out, rx_buf + rx_slot * BUF_SIZE, len);
            rx_frames++;
        } else {
            rx_bad++;
        }
        d->vlan = 0;
        __asm__ volatile("dmb sy" ::: "memory");
        d->status = OWN | (rx_slot == NRX - 1 ? EOR : 0) | BUF_SIZE;
        rx_slot = (rx_slot + 1) % NRX;
        if (good)
            return len;
    }
}

uint32_t rtl8125_irq_ack(void)
{
    return 0;                                   /* polled */
}
