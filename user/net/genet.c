/*
 * Driver for the Broadcom GENET v5 Ethernet MAC of the Raspberry Pi 4
 * (BCM2711), with its external BCM54213PE gigabit PHY on MDIO address 1.
 *
 * Runs inside io-net at EL0. Register layout and bit names follow the
 * GENET documentation as reflected in the public device-tree binding and
 * the names used by other open drivers; the code is NSK's own.
 *
 * The descriptors of a GENET ring are registers inside the MAC, not memory.
 * Only the packet buffers are DMA memory. One receive and one transmit
 * ring are used: receive ring 16 (the default queue) and transmit ring 0.
 *
 * Tested on QEMU's raspi4b model only. On real hardware expect to revisit
 * the PHY set-up (RGMII delays) and the link speed handling.
 */
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include "neutrino.h"
#include "genet.h"

/* ---- registers (byte offsets) ---- */
#define SYS_REV_CTRL            0x0000
#define SYS_PORT_CTRL           0x0004
#define   PORT_MODE_EXT_GPHY      3
#define SYS_RBUF_FLUSH_CTRL     0x0008
#define SYS_TBUF_FLUSH_CTRL     0x000c
#define EXT_RGMII_OOB_CTRL      0x008c
#define   RGMII_LINK              (1u << 4)
#define   OOB_DISABLE             (1u << 5)
#define   RGMII_MODE_EN           (1u << 6)
#define   ID_MODE_DIS             (1u << 16)
#define INTRL2_0_STAT           0x0200
#define INTRL2_0_CLEAR          0x0208
#define INTRL2_0_MASK_SET       0x0210
#define INTRL2_0_MASK_CLEAR     0x0214
#define   IRQ_RXDMA_MBDONE        (1u << 13)
#define   IRQ_RXDMA_PDONE         (1u << 14)
#define   IRQ_RXDMA_BDONE         (1u << 15)
#define INTRL2_1_MASK_SET       0x0250
#define RBUF_CTRL               0x0300
#define   RBUF_64B_EN             (1u << 0)     /* 64-byte status block before each frame */
#define   RBUF_ALIGN_2B           (1u << 1)     /* then 2 bytes, so the IP header is aligned */
#define RBUF_TBUF_SIZE_CTRL     0x03b4
#define TBUF_CTRL               0x0600
#define   TBUF_64B_EN             (1u << 0)     /* 64-byte status block before each frame */
#define UMAC_CMD                0x0808
#define   CMD_TX_EN               (1u << 0)
#define   CMD_RX_EN               (1u << 1)
#define   CMD_SPEED_SHIFT         2             /* 0: 10, 1: 100, 2: 1000 Mbit/s */
#define   CMD_SW_RESET            (1u << 13)
#define   CMD_LCL_LOOP_EN         (1u << 15)
#define UMAC_MAC0               0x080c
#define UMAC_MAC1               0x0810
#define UMAC_MAX_FRAME_LEN      0x0814
#define UMAC_MIB_CTRL           0x0d80
#define UMAC_MDIO_CMD           0x0e14
#define   MDIO_START_BUSY         (1u << 29)
#define   MDIO_RD                 (2u << 26)
#define   MDIO_WR                 (1u << 26)

#define RDMA                    0x2000
#define TDMA                    0x4000
#define DESC(dma, i)            ((dma) + (i) * 12)      /* length_status, addr lo, addr hi */
#define RING(dma, r)            ((dma) + 0xc00 + (r) * 0x40)
#define DMA_RING_CFG(dma)       ((dma) + 0x1040)
#define DMA_CTRL(dma)           ((dma) + 0x1044)
#define   DMA_EN                  (1u << 0)
#define DMA_SCB_BURST_SIZE(dma) ((dma) + 0x104c)

/* ring registers; pointers count 32-bit words in the descriptor area */
#define RDMA_WRITE_PTR          0x00
#define RDMA_PROD_INDEX         0x08
#define RDMA_CONS_INDEX         0x0c
#define RDMA_XON_XOFF_THRESH    0x28
#define RDMA_READ_PTR           0x2c
#define TDMA_READ_PTR           0x00
#define TDMA_CONS_INDEX         0x08
#define TDMA_PROD_INDEX         0x0c
#define TDMA_FLOW_PERIOD        0x28
#define TDMA_WRITE_PTR          0x2c
#define RING_BUF_SIZE           0x10
#define RING_START_ADDR         0x14
#define RING_END_ADDR           0x1c
#define RING_MBUF_DONE_THRESH   0x24

/* descriptor length_status */
#define DESC_LEN_SHIFT          16
#define DESC_EOP                (1u << 14)
#define DESC_SOP                (1u << 13)
#define DESC_TX_QTAG            (0x3fu << 7)
#define DESC_TX_APPEND_CRC      (1u << 6)

#define RXQ                     16              /* the default ring: unfiltered frames arrive here */
#define TXQ                     0               /* any enabled ring transmits. Ring 0 rather than
                                                   16 because the QEMU fork this was developed on
                                                   only ever treats transmit ring 0 as enabled */
#define NDESC                   64              /* descriptors used, per direction */
#define BUF_SIZE                2048
#define RX_HEADROOM             66              /* status block + 2 alignment bytes */
#define TX_HEADROOM             64              /* status block (all zero: no offloads) */
#define PHY_ADDR                1

static volatile uint32_t *reg;
static uint8_t *rx_buf, *tx_buf;                /* DMA memory, NDESC * BUF_SIZE each */
static unsigned rx_cons, rx_slot;               /* frames taken; next descriptor to read */
static unsigned tx_prod, tx_slot;

static inline uint32_t rd(uint32_t off) { return reg[off / 4]; }
static inline void wr(uint32_t off, uint32_t v) { reg[off / 4] = v; }

static int mdio(int write, int phy_reg, int value)
{
    wr(UMAC_MDIO_CMD, (write ? MDIO_WR : MDIO_RD) | PHY_ADDR << 21 | (uint32_t)phy_reg << 16 |
                      (uint32_t)(value & 0xffff));
    wr(UMAC_MDIO_CMD, rd(UMAC_MDIO_CMD) | MDIO_START_BUSY);
    for (int i = 0; i < 100; i++) {
        if (!(rd(UMAC_MDIO_CMD) & MDIO_START_BUSY))
            return (int)(rd(UMAC_MDIO_CMD) & 0xffff);
        usleep(1000);
    }
    return -1;
}

/* Link state from the PHY's standard registers, and the speed to run at. */
int genet_link(int *speed)
{
    int bmsr = mdio(0, 1, 0);
    bmsr = mdio(0, 1, 0);                       /* the link bit latches low: read twice */
    if (bmsr < 0 || !(bmsr & 0x0004))
        return 0;
    int gig = mdio(0, 10, 0), lpa = mdio(0, 5, 0);
    *speed = gig > 0 && (gig & 0x0c00) ? 1000 : lpa > 0 && (lpa & 0x0180) ? 100 : 10;
    uint32_t cmd = rd(UMAC_CMD) & ~(3u << CMD_SPEED_SHIFT);
    wr(UMAC_CMD, cmd | (uint32_t)(*speed == 1000 ? 2 : *speed == 100 ? 1 : 0) << CMD_SPEED_SHIFT);
    return 1;
}

static void ring_setup(uint32_t dma, int q, uint64_t buf_phys)
{
    uint32_t r = RING(dma, q);
    for (unsigned i = 0; i < NDESC; i++) {
        uint64_t pa = buf_phys + (uint64_t)i * BUF_SIZE;
        wr(DESC(dma, i) + 0, 0);
        wr(DESC(dma, i) + 4, (uint32_t)pa);
        wr(DESC(dma, i) + 8, (uint32_t)(pa >> 32));
    }
    wr(DMA_SCB_BURST_SIZE(dma), 8);
    wr(r + RING_START_ADDR, 0);
    wr(r + RING_END_ADDR, NDESC * 3 - 1);
    wr(r + RING_BUF_SIZE, NDESC << 16 | BUF_SIZE);
    wr(r + RING_MBUF_DONE_THRESH, 1);
}

int genet_init(uint64_t reg_base, uint8_t mac[6])
{
    uint64_t rx_phys, tx_phys;

    reg = mmap_device_memory(0, 0x10000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, reg_base);
    rx_buf = nsk_dma_alloc(NDESC * BUF_SIZE, &rx_phys);
    tx_buf = nsk_dma_alloc(NDESC * BUF_SIZE, &tx_phys);
    if (reg == MAP_FAILED || rx_buf == MAP_FAILED || tx_buf == MAP_FAILED)
        return -errno;
    if (((rd(SYS_REV_CTRL) >> 24) & 0xf) != 6)  /* major 6 is how GENET v5 identifies */
        return -ENOENT;

    /* After power-on the UMAC is held in reset until this register has been
     * written, and touching a UMAC register before that ends in an SError
     * on a real Pi 4. So this comes before anything else. */
    wr(SYS_RBUF_FLUSH_CTRL, 1);
    usleep(1000);
    wr(SYS_RBUF_FLUSH_CTRL, 0);
    usleep(1000);

    /* QEMU, or a firmware that booted from the network, leaves the board's
     * MAC address in the UMAC. The Pi firmware booting from SD does not. */
    uint32_t m0 = rd(UMAC_MAC0), m1 = rd(UMAC_MAC1);
    mac[0] = (uint8_t)(m0 >> 24); mac[1] = (uint8_t)(m0 >> 16); mac[2] = (uint8_t)(m0 >> 8);
    mac[3] = (uint8_t)m0;         mac[4] = (uint8_t)(m1 >> 8);  mac[5] = (uint8_t)m1;
    if (!(m0 | m1)) {                           /* none: a locally administered one */
        static const uint8_t fallback[6] = { 0x02, 0x4e, 0x53, 0x4b, 0x00, 0x01 };
        memcpy(mac, fallback, 6);
    }

    /* reset the MAC */
    wr(UMAC_CMD, 0);
    wr(UMAC_CMD, CMD_SW_RESET | CMD_LCL_LOOP_EN);
    usleep(1000);
    wr(UMAC_CMD, 0);
    wr(SYS_PORT_CTRL, PORT_MODE_EXT_GPHY);
    wr(UMAC_MIB_CTRL, 7);
    wr(UMAC_MIB_CTRL, 0);
    wr(UMAC_MAX_FRAME_LEN, 1536);
    wr(RBUF_CTRL, rd(RBUF_CTRL) | RBUF_64B_EN | RBUF_ALIGN_2B);
    wr(TBUF_CTRL, rd(TBUF_CTRL) | TBUF_64B_EN);
    wr(RBUF_TBUF_SIZE_CTRL, 1);
    wr(UMAC_MAC0, (uint32_t)mac[0] << 24 | mac[1] << 16 | mac[2] << 8 | mac[3]);
    wr(UMAC_MAC1, (uint32_t)mac[4] << 8 | mac[5]);

    /* RGMII to the external PHY ("rgmii-rxid" on the Pi 4) */
    wr(EXT_RGMII_OOB_CTRL, (rd(EXT_RGMII_OOB_CTRL) & ~OOB_DISABLE) | RGMII_LINK | RGMII_MODE_EN |
                           ID_MODE_DIS);

    /* all interrupts off, then the rings */
    wr(INTRL2_0_MASK_SET, ~0u);
    wr(INTRL2_0_CLEAR, ~0u);
    wr(INTRL2_1_MASK_SET, ~0u);
    wr(DMA_CTRL(RDMA), 0);
    wr(DMA_CTRL(TDMA), 0);
    wr(SYS_TBUF_FLUSH_CTRL, 1);
    usleep(1000);
    wr(SYS_TBUF_FLUSH_CTRL, 0);

    ring_setup(RDMA, RXQ, rx_phys);
    wr(RING(RDMA, RXQ) + RDMA_WRITE_PTR, 0);
    wr(RING(RDMA, RXQ) + RDMA_READ_PTR, 0);
    wr(RING(RDMA, RXQ) + RDMA_PROD_INDEX, 0);
    wr(RING(RDMA, RXQ) + RDMA_CONS_INDEX, 0);
    wr(RING(RDMA, RXQ) + RDMA_XON_XOFF_THRESH, 5 << 16 | NDESC >> 4);
    ring_setup(TDMA, TXQ, tx_phys);
    wr(RING(TDMA, TXQ) + TDMA_READ_PTR, 0);
    wr(RING(TDMA, TXQ) + TDMA_WRITE_PTR, 0);
    wr(RING(TDMA, TXQ) + TDMA_CONS_INDEX, 0);
    wr(RING(TDMA, TXQ) + TDMA_PROD_INDEX, 0);
    wr(RING(TDMA, TXQ) + TDMA_FLOW_PERIOD, 0);
    rx_cons = rx_slot = tx_prod = tx_slot = 0;

    wr(DMA_RING_CFG(RDMA), 1u << RXQ);
    wr(DMA_RING_CFG(TDMA), 1u << TXQ);
    wr(DMA_CTRL(RDMA), DMA_EN | 1u << (RXQ + 1));       /* ring buffer enable bits start at 1 */
    wr(DMA_CTRL(TDMA), DMA_EN | 1u << (TXQ + 1));

    wr(INTRL2_0_MASK_CLEAR, IRQ_RXDMA_MBDONE | IRQ_RXDMA_PDONE | IRQ_RXDMA_BDONE);
    wr(UMAC_CMD, rd(UMAC_CMD) | 2u << CMD_SPEED_SHIFT | CMD_TX_EN | CMD_RX_EN);
    return 0;
}

uint32_t genet_irq_ack(void)
{
    uint32_t stat = rd(INTRL2_0_STAT);
    wr(INTRL2_0_CLEAR, stat);
    return stat;
}

int genet_send(const void *frame, size_t len)
{
    unsigned done = rd(RING(TDMA, TXQ) + TDMA_CONS_INDEX) & 0xffff;
    if (((tx_prod - done) & 0xffff) >= NDESC - 1)
        return -EAGAIN;                                 /* the MAC has not caught up */
    if (len > GENET_MTU_FRAME)
        return -EINVAL;

    uint8_t *buf = tx_buf + tx_slot * BUF_SIZE;
    memset(buf, 0, TX_HEADROOM);
    memcpy(buf + TX_HEADROOM, frame, len);
    if (len < 60) {                                     /* minimum Ethernet frame */
        memset(buf + TX_HEADROOM + len, 0, 60 - len);
        len = 60;
    }
    wr(DESC(TDMA, tx_slot), (uint32_t)(len + TX_HEADROOM) << DESC_LEN_SHIFT | DESC_TX_QTAG | DESC_TX_APPEND_CRC |
                            DESC_SOP | DESC_EOP);
    tx_slot = (tx_slot + 1) % NDESC;
    tx_prod = (tx_prod + 1) & 0xffff;
    wr(RING(TDMA, TXQ) + TDMA_PROD_INDEX, tx_prod);       /* this starts transmission */
    return 0;
}

size_t genet_recv(void *out)
{
    for (;;) {
        unsigned prod = rd(RING(RDMA, RXQ) + RDMA_PROD_INDEX) & 0xffff;
        if (prod == rx_cons)
            return 0;
        uint32_t status = rd(DESC(RDMA, rx_slot));
        size_t len = status >> DESC_LEN_SHIFT;
        const uint8_t *buf = rx_buf + rx_slot * BUF_SIZE;
        int good = (status & DESC_SOP) && (status & DESC_EOP) && len > RX_HEADROOM &&
                   len - RX_HEADROOM <= GENET_MTU_FRAME;
        if (good)
            memcpy(out, buf + RX_HEADROOM, len - RX_HEADROOM);

        rx_slot = (rx_slot + 1) % NDESC;
        rx_cons = (rx_cons + 1) & 0xffff;
        wr(RING(RDMA, RXQ) + RDMA_CONS_INDEX, rx_cons);   /* hands the buffer back */
        if (good)
            return len - RX_HEADROOM;
    }
}
