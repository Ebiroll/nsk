/*
 * Cadence GEM Ethernet MAC (Raspberry Pi 5), the one inside the RP1 I/O
 * chip. Written from the register layout and the bring-up order of the QNX
 * BSP's devnp-cgem driver for the same board.
 *
 * RP1 sits behind PCIe. This driver does not bring PCIe up: it relies on
 * the firmware leaving the link and RP1's address windows configured, which
 * it does with "pciex4_reset=0" in config.txt (QEMU: -M
 * raspi5b,pcie2-preinit=on). Then
 *   - RP1's peripherals appear at 0x1c_0000_0000 (real firmware) or
 *     0x1f_0000_0000 (QEMU); init finds which. The GEM is at +0x100000 and
 *     the GPIO block (the PHY's reset line is GPIO 32) at +0xd0000;
 *   - RP1 reaches the board's RAM through an inbound window of the PCIe
 *     controller. The firmware puts it at PCI address 0 (Linux later moves
 *     it to 64 GiB), so the offset is read back from the controller, and
 *     descriptors carry 64-bit addresses to be right in either case.
 *
 * The interrupt comes through RP1's MSI-X machinery, which rp1.c sets up.
 * If that fails, io-net polls every 10 ms instead: slower, still correct.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>
#include "gem.h"
#include "rp1.h"

#define PCIE2_BASE      0x1000120000UL  /* the PCIe controller RP1 hangs on */
#define RC_BAR2_CONFIG  0x4034          /* its inbound window for RAM: PCI base and size code */
#define RP1_GPIO_FROM_GEM (-0x30000L)   /* the GPIO block, relative to the GEM */
#define PHY_ADDR        1
#define PHY_RESET_GPIO  32

/* registers */
#define NCR             0x000
#define  NCR_RE         (1u << 2)
#define  NCR_TE         (1u << 3)
#define  NCR_MPE        (1u << 4)       /* MDIO enable */
#define  NCR_CLRSTAT    (1u << 5)
#define  NCR_TSTART     (1u << 9)
#define NCFGR           0x004
#define  NCFGR_SPD      (1u << 0)       /* 100 Mbit/s */
#define  NCFGR_FD       (1u << 1)
#define  NCFGR_MTI      (1u << 6)       /* multicast hash on */
#define  NCFGR_GBE      (1u << 10)
#define  NCFGR_DRFCS    (1u << 17)      /* do not store the checksum */
#define  NCFGR_CLK(n)   ((uint32_t)(n) << 18)
#define  NCFGR_DBW(n)   ((uint32_t)(n) << 21)
#define NSR             0x008
#define  NSR_IDLE       (1u << 2)
#define DMACFG          0x010
#define  DMACFG_ADDR64  (1u << 30)
#define TSR             0x014
#define RBQP            0x018
#define TBQP            0x01c
#define RSR             0x020
#define ISR             0x024
#define IER             0x028
#define IDR             0x02c
#define MAN             0x034
#define HRB             0x080
#define HRT             0x084
#define SA1B            0x088
#define SA1T            0x08c
#define USRIO           0x0c0
#define MID             0x0fc
#define DCFG1           0x280
#define DCFG6           0x294
#define  DCFG6_DAW64    (1u << 23)
#define TBQP_Q(q)       (0x440 + ((q) - 1) * 4)
#define RBQP_Q(q)       (0x480 + ((q) - 1) * 4)
#define TBQPH           0x4c8
#define RBQPH           0x4d4

/* descriptors: four words with 64-bit addressing. Word 0 is the buffer
 * address (and, for receive, two flags), word 1 status and control, word 2
 * the upper half of the address. */
#define RXD_USED        (1u << 0)       /* set by the MAC: a frame is in the buffer */
#define RXD_WRAP        (1u << 1)
#define RXD_SOF         (1u << 14)
#define RXD_EOF         (1u << 15)
#define TXD_LAST        (1u << 15)
#define TXD_WRAP        (1u << 30)
#define TXD_USED        (1u << 31)      /* ours again: sent, or never given */

#define NRX             64
#define NTX             64
#define BUF_SIZE        2048
#define MAX_FRAME       1518

struct desc { uint32_t addr, ctrl, addr_hi, unused; };

static volatile uint32_t *reg, *gpio;
static volatile struct desc *rxd, *txd, *idle;  /* idle: one-entry rings for the unused queues */
static uint8_t *rx_buf, *tx_buf;
static uint64_t rx_phys, tx_phys;
static unsigned rx_slot, tx_slot;
static uint64_t DMA_OFFSET;                     /* RAM as RP1 sees it: PCI address of physical 0 */

static inline uint32_t rd(uint32_t off) { return reg[off / 4]; }
static inline void wr(uint32_t off, uint32_t v) { reg[off / 4] = v; }

static int mdio(int write, int phy_reg, int value)
{
    for (int i = 0; i < 100 && !(rd(NSR) & NSR_IDLE); i++)
        usleep(100);
    wr(MAN, 1u << 30 | (write ? 1u << 28 : 2u << 28) | (uint32_t)PHY_ADDR << 23 |
            (uint32_t)phy_reg << 18 | 2u << 16 | (uint32_t)(value & 0xffff));
    for (int i = 0; i < 100; i++) {
        if (rd(NSR) & NSR_IDLE)
            return (int)(rd(MAN) & 0xffff);
        usleep(100);
    }
    return -1;
}

int gem_link(int *speed)
{
    int bmsr = mdio(0, 1, 0);
    bmsr = mdio(0, 1, 0);                       /* the link bit latches low: read twice */
    if (bmsr < 0 || bmsr == 0xffff || !(bmsr & 0x0004))
        return 0;
    int gig = mdio(0, 10, 0), lpa = mdio(0, 5, 0);
    *speed = gig > 0 && (gig & 0x0c00) ? 1000 : lpa > 0 && (lpa & 0x0180) ? 100 : 10;
    uint32_t cfg = rd(NCFGR) & ~(NCFGR_SPD | NCFGR_FD | NCFGR_GBE);
    wr(NCFGR, cfg | NCFGR_FD | (*speed == 1000 ? NCFGR_GBE : *speed == 100 ? NCFGR_SPD : 0));
    return 1;
}

/* The PHY's reset line is RP1 GPIO 32, bank 1 pin 4: make it a plain
 * output and drive it high. Each RP1 register has write-to-set and
 * write-to-clear aliases at +0x2000 and +0x3000. */
static void phy_out_of_reset(void)
{
    enum { IO_BANK1 = 0x4000, RIO_BANK1 = 0x14000, PADS_BANK1 = 0x24000, SET = 0x2000, CLR = 0x3000 };
    unsigned pin = PHY_RESET_GPIO - 28;
    gpio[(RIO_BANK1 + CLR + 0x0) / 4] = 1u << pin;          /* low first: a clean reset pulse */
    gpio[(RIO_BANK1 + SET + 0x4) / 4] = 1u << pin;          /* output enable */
    gpio[(PADS_BANK1 + CLR + 4 + pin * 4) / 4] = 1u << 7;   /* pad: output not disabled */
    gpio[(IO_BANK1 + pin * 8 + 4) / 4] = 5;                 /* function 5: this register block */
    usleep(10000);
    gpio[(RIO_BANK1 + SET + 0x0) / 4] = 1u << pin;          /* high: out of reset */
    usleep(50000);
}

/* The BCM54213PE on the Pi 5 has to delay both RGMII clocks itself
 * ("rgmii-id"); the same two writes as Linux's bcm54xx driver makes. */
static void phy_rgmii_delays(void)
{
    if (mdio(0, 2, 0) != 0x600d)                /* not a Broadcom PHY (QEMU's is generic) */
        return;
    mdio(1, 0x18, 0x7007);
    int v = mdio(0, 0x18, 0);
    if (v >= 0)
        mdio(1, 0x18, 0x8000 | 0x0007 | v | 0x0100);        /* RXC delay */
    mdio(1, 0x1c, 0x03 << 10);
    v = mdio(0, 0x1c, 0);
    if (v >= 0)
        mdio(1, 0x1c, 0x8000 | 0x03 << 10 | (v & 0x03ff) | 0x0200);   /* TXC delay */
}

/* Do not offer Energy-Efficient Ethernet. This driver does no low-power
 * idle signalling; with EEE negotiated the PHY puts the link to sleep by
 * itself between frames, and against some link partners (a Realtek USB
 * adapter) frames were then lost in both directions with no error counted
 * anywhere, and the link dropped now and then. The EEE advertisement is
 * register 7.0x3c, reached through registers 13 and 14 (clause 45 over
 * clause 22); it takes effect at the autonegotiation that follows. */
static void phy_no_eee(void)
{
    mdio(1, 13, 7);                             /* device 7, */
    mdio(1, 14, 0x3c);                          /* register 0x3c, */
    mdio(1, 13, 0x4000 | 7);                    /* its data: */
    mdio(1, 14, 0);                             /* no EEE for 100BASE-TX or 1000BASE-T */
}

int gem_init(uint64_t reg_base, uint8_t mac[6])
{
    uint64_t ring_phys;

    reg = mmap_device_memory(0, 0x4000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, reg_base);
    gpio = mmap_device_memory(0, 0x30000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
                              reg_base + RP1_GPIO_FROM_GEM);
    volatile struct desc *rings = nsk_dma_alloc((NRX + NTX + 2) * sizeof(struct desc), &ring_phys);
    rx_buf = nsk_dma_alloc(NRX * BUF_SIZE, &rx_phys);
    tx_buf = nsk_dma_alloc(NTX * BUF_SIZE, &tx_phys);
    if (reg == MAP_FAILED || gpio == MAP_FAILED || (void *)rings == MAP_FAILED ||
        rx_buf == MAP_FAILED || tx_buf == MAP_FAILED)
        return -errno;

    volatile uint32_t *rc = mmap_device_memory(0, 0x10000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
                                               PCIE2_BASE);
    if ((void *)rc != MAP_FAILED) {
        uint64_t bar = (uint64_t)rc[(RC_BAR2_CONFIG + 4) / 4] << 32 | rc[RC_BAR2_CONFIG / 4];
        DMA_OFFSET = bar & 0x1f ? bar & ~0xfffUL : 0;       /* a size code of 0: window off */
    }

    uint32_t id = rd(MID);
    if (id == 0 || id == 0xffffffffu || id == 0xdeaddeadu)      /* RP1 not set up by the firmware */
        return -ENOENT;
    if (!(rd(DCFG6) & DCFG6_DAW64))
        return -EOPNOTSUPP;                      /* RAM is above 4 GiB as RP1 sees it */

    /* stop everything, keep MDIO */
    wr(IDR, ~0u);
    wr(NCR, NCR_MPE | NCR_CLRSTAT);
    wr(NCR, NCR_MPE);
    (void)rd(ISR);
    wr(ISR, ~0u);
    wr(TSR, ~0u);
    wr(RSR, ~0u);

    uint32_t dbw = (rd(DCFG1) >> 25) & 7;
    uint32_t cfg = NCFGR_CLK(5) | NCFGR_DBW(dbw == 4 ? 2 : dbw == 2 ? 1 : 0);  /* MDC = pclk / 96 */
    wr(NCFGR, cfg);
    wr(USRIO, 1);                               /* RGMII */

    phy_out_of_reset();
    phy_rgmii_delays();
    phy_no_eee();
    mdio(1, 0, 0x1200);                         /* autonegotiate, restart */

    /* The address the MAC already has (QEMU and the firmware's network boot
     * leave one), or a locally administered one. */
    uint32_t lo = rd(SA1B), hi = rd(SA1T);
    mac[0] = (uint8_t)lo; mac[1] = (uint8_t)(lo >> 8); mac[2] = (uint8_t)(lo >> 16);
    mac[3] = (uint8_t)(lo >> 24); mac[4] = (uint8_t)hi; mac[5] = (uint8_t)(hi >> 8);
    if (!(lo | (hi & 0xffff))) {
        static const uint8_t fallback[6] = { 0x02, 0x4e, 0x53, 0x4b, 0x00, 0x05 };
        memcpy(mac, fallback, 6);
    }

    rxd = rings;
    txd = rings + NRX;
    idle = rings + NRX + NTX;
    for (unsigned i = 0; i < NRX; i++) {
        uint64_t bus = rx_phys + (uint64_t)i * BUF_SIZE + DMA_OFFSET;
        rxd[i].ctrl = 0;
        rxd[i].addr_hi = (uint32_t)(bus >> 32);
        rxd[i].addr = (uint32_t)bus | (i == NRX - 1 ? RXD_WRAP : 0);
    }
    for (unsigned i = 0; i < NTX; i++) {
        uint64_t bus = tx_phys + (uint64_t)i * BUF_SIZE + DMA_OFFSET;
        txd[i].addr = (uint32_t)bus;
        txd[i].addr_hi = (uint32_t)(bus >> 32);
        txd[i].ctrl = TXD_USED | (i == NTX - 1 ? TXD_WRAP : 0);
    }
    /* the priority queues this driver does not use: rings that are never ready */
    idle[0].addr = 0; idle[0].addr_hi = 0; idle[0].ctrl = TXD_USED | TXD_WRAP;
    idle[1].addr = RXD_USED | RXD_WRAP; idle[1].addr_hi = 0; idle[1].ctrl = 0;
    uint64_t ring_bus = ring_phys + DMA_OFFSET;
    uint64_t idle_bus = ring_bus + (NRX + NTX) * sizeof(struct desc);
    uint32_t queues = rd(DCFG6) & 0xfe;
    for (unsigned q = 1; q < 8; q++)
        if (queues & (1u << q)) {
            wr(TBQP_Q(q), (uint32_t)idle_bus);
            wr(RBQP_Q(q), (uint32_t)(idle_bus + sizeof(struct desc)));
        }
    rx_slot = tx_slot = 0;

    wr(RBQPH, (uint32_t)(ring_bus >> 32));
    wr(TBQPH, (uint32_t)(ring_bus >> 32));
    wr(DMACFG, 16 | 3u << 8 | 1u << 10 | (uint32_t)(BUF_SIZE / 64) << 16 | DMACFG_ADDR64);
    wr(RBQP, (uint32_t)ring_bus);
    wr(TBQP, (uint32_t)(ring_bus + NRX * sizeof(struct desc)));

    wr(SA1B, mac[0] | mac[1] << 8 | mac[2] << 16 | (uint32_t)mac[3] << 24);
    wr(SA1T, mac[4] | mac[5] << 8);
    wr(HRB, ~0u);                               /* every multicast frame: the stack filters */
    wr(HRT, ~0u);
    wr(NCFGR, cfg | NCFGR_DRFCS | NCFGR_MTI | NCFGR_FD | NCFGR_GBE);
    wr(NCR, NCR_MPE | NCR_RE | NCR_TE);
    return 0;
}

/* Turn the MAC's interrupt on, through RP1's MSI-X: returns the interrupt
 * number for InterruptAttachEvent, or 0 to stay polled. */
int gem_irq_setup(void)
{
    int irq = rp1_irq_enable(RP1_IRQ_ETH);
    if (irq < 0) {
        printf("io-net: no RP1 interrupt (step %d): the Ethernet is polled\n", -irq);
        return 0;
    }
    wr(IER, 1u << 1 | 1u << 2 | 1u << 10);      /* frame received, no buffer, overrun */
    return irq;
}

uint32_t gem_irq_ack(void)
{
    uint32_t stat = rd(ISR);
    wr(ISR, stat);
    rp1_irq_ack(RP1_IRQ_ETH);                   /* RP1 may now report the line again */
    return stat;
}

int gem_send(const void *frame, size_t len)
{
    volatile struct desc *d = &txd[tx_slot];
    if (!(d->ctrl & TXD_USED))
        return -EAGAIN;                         /* the MAC has not sent this slot's last frame */
    if (len > MAX_FRAME)
        return -EINVAL;
    uint8_t *buf = tx_buf + tx_slot * BUF_SIZE;
    memcpy(buf, frame, len);
    if (len < 60) {                             /* minimum Ethernet frame */
        memset(buf + len, 0, 60 - len);
        len = 60;
    }
    d->ctrl = (uint32_t)len | TXD_LAST | (tx_slot == NTX - 1 ? TXD_WRAP : 0);   /* USED off: the MAC's */
    tx_slot = (tx_slot + 1) % NTX;
    wr(NCR, rd(NCR) | NCR_TSTART);
    return 0;
}

size_t gem_recv(void *out)
{
    for (;;) {
        volatile struct desc *d = &rxd[rx_slot];
        if (!(d->addr & RXD_USED))
            return 0;
        uint32_t ctrl = d->ctrl;
        size_t len = ctrl & 0x1fff;
        int good = (ctrl & RXD_SOF) && (ctrl & RXD_EOF) && len && len <= MAX_FRAME;
        if (good)
            memcpy(out, rx_buf + rx_slot * BUF_SIZE, len);
        d->ctrl = 0;
        d->addr &= ~RXD_USED;                   /* the buffer is the MAC's again */
        rx_slot = (rx_slot + 1) % NRX;
        wr(RSR, ~0u);
        if (good)
            return len;
    }
}
