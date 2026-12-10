/*
 * RP1 interrupts for the Raspberry Pi 5, after the QNX BSP's msix-rp1.
 *
 * RP1 is a PCIe device, so its 64 interrupt lines do not reach the CPU as
 * wires. Each is sent as an MSI-X message: a write of the line's number to
 * a "doorbell" address. On the BCM2712 that address belongs to the MIP,
 * which turns message n into interrupt 160 + n of the GIC. Four things have
 * to agree before that works, and rp1_irq_enable() sets them up:
 *
 *   1. the PCIe controller lets RP1's write to the doorbell (PCI address
 *      0xff_ffff_f000) through to the MIP: an inbound window;
 *   2. the MIP forwards the messages to the CPU (not to the VideoCore),
 *      as edges;
 *   3. RP1's MSI-X table says, per line: write your number to the doorbell;
 *   4. RP1's own MSIX_CFG register enables the line. With IACK enabled, a
 *      line that stays active sends one message and then waits until the
 *      driver has acknowledged (rp1_irq_ack), so a level interrupt is not
 *      lost and not repeated without end.
 *
 * Used by io-net (the Ethernet MAC, line 6) and devusb (the xHCI controllers,
 * lines 31 and 36), each from its own process: a later caller sets up only
 * its own line and leaves the others as they are.
 *
 * Like the Ethernet driver, this relies on the firmware having left PCIe
 * up and RP1's BARs assigned (pciex4_reset=0).
 */
#include <stdint.h>
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>
#include "rp1.h"

#define RC_BASE             0x1000120000UL      /* PCIe controller ("root complex") */
#define RC_CFG_COMMAND      0x04
#define RC_CFG_BUSES        0x18
#define RC_WIN0_PCI_LO      0x400c
#define RC_WIN0_PCI_HI      0x4010
#define RC_WIN0_BASE_LIMIT  0x4070
#define RC_WIN0_BASE_HI     0x4080
#define RC_EXT_CFG_DATA     0x8000              /* the selected device's configuration space */
#define RC_EXT_CFG_INDEX    0x9000
#define RC_INBOUND_WINDOWS  10

#define MIP_BASE            0x1000130000UL
#define MIP_INT_CFGL_HOST   0x20
#define MIP_INT_CFGH_HOST   0x30
#define MIP_INT_MASKL_HOST  0x40
#define MIP_INT_MASKH_HOST  0x50
#define MIP_INT_MASKL_VPU   0x60
#define MIP_INT_MASKH_VPU   0x70
#define MIP_DOORBELL_PCI    0xfffffff000UL      /* where RP1 writes its messages */

#define RP1_VENDOR_DEVICE   0x00011de4u
#define RP1_MSIX_CFG_OFF    0x108000            /* in BAR1 */
#define RP1_MSIX_CFG(n)     (0x008 + (n) * 4)
#define RP1_SET             0x800               /* write-to-set alias of this block */
#define MSIX_CFG_ENABLE     (1u << 0)
#define MSIX_CFG_IACK       (1u << 2)
#define MSIX_CFG_IACK_EN    (1u << 3)

#define PCI_COMMAND         0x04
#define PCI_BAR(n)          (0x10 + (n) * 4)
#define PCI_CAP_PTR         0x34
#define PCI_CAP_MSIX        0x11

static volatile uint32_t *rc, *msix_cfg;
static uint32_t cfg_index;

static void *map(uint64_t phys, size_t len)
{
    return mmap_device_memory(0, len, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, phys);
}

static uint32_t cfg_rd(uint32_t reg)
{
    rc[RC_EXT_CFG_INDEX / 4] = cfg_index;
    return rc[(RC_EXT_CFG_DATA + (reg & 0xffc)) / 4];
}

static void cfg_wr(uint32_t reg, uint32_t v)
{
    rc[RC_EXT_CFG_INDEX / 4] = cfg_index;
    rc[(RC_EXT_CFG_DATA + (reg & 0xffc)) / 4] = v;
}

/* Inbound window n (1..10): its PCI address and size, and where it leads. */
static uint32_t ibar_cfg(unsigned n)   { return n <= 3 ? 0x402c + (n - 1) * 8 : 0x40d4 + (n - 4) * 8; }
static uint32_t ibar_remap(unsigned n) { return n <= 3 ? 0x40ac + (n - 1) * 8 : 0x410c + (n - 4) * 8; }

static int doorbell_window(void)
{
    unsigned spare = 0;
    for (unsigned n = 1; n <= RC_INBOUND_WINDOWS; n++) {
        uint64_t cfg = (uint64_t)rc[(ibar_cfg(n) + 4) / 4] << 32 | rc[ibar_cfg(n) / 4];
        uint64_t remap = (uint64_t)rc[(ibar_remap(n) + 4) / 4] << 32 | rc[ibar_remap(n) / 4];
        if ((cfg & 0x1f) && (remap & 1) && (cfg & ~0xfffUL) == MIP_DOORBELL_PCI &&
            (remap & ~0xfffUL) == MIP_BASE)
            return 0;                           /* the firmware made it already */
        if (!spare && !(cfg & 0x1f))
            spare = n;
    }
    if (!spare)
        return -1;
    rc[ibar_cfg(spare) / 4] = (uint32_t)MIP_DOORBELL_PCI | 0x1c;        /* 0x1c: 4 KiB */
    rc[(ibar_cfg(spare) + 4) / 4] = (uint32_t)(MIP_DOORBELL_PCI >> 32);
    rc[ibar_remap(spare) / 4] = (uint32_t)MIP_BASE | 1;
    rc[(ibar_remap(spare) + 4) / 4] = (uint32_t)(MIP_BASE >> 32);
    return 0;
}

/* Returns the GIC interrupt number for RP1 line `line`, or a negative step
 * number if RP1 or its MSI-X machinery is not as expected. */
int rp1_irq_enable(unsigned line)
{
    rc = map(RC_BASE, 0xa000);
    volatile uint32_t *mip = map(MIP_BASE, 0x1000);
    if ((void *)rc == MAP_FAILED || (void *)mip == MAP_FAILED)
        return -1;

    uint32_t buses = rc[RC_CFG_BUSES / 4];
    uint32_t bus = (buses >> 8) & 0xff;                     /* the bus behind the root port */
    if (!bus) {
        /* The real firmware (2025/08) scans PCIe but leaves the root port's
         * bus numbers at 0, so no configuration request would reach RP1.
         * Number them as Linux does: primary 0, secondary and subordinate 1. */
        rc[RC_CFG_BUSES / 4] = (buses & 0xff000000u) | 0x00010100u;
        bus = 1;
    }
    cfg_index = bus << 20;                                  /* device 0, function 0 on it */
    if (cfg_rd(0) != RP1_VENDOR_DEVICE)
        return -3;

    /* where the CPU sees RP1's BARs: through outbound window 0 */
    uint32_t bar0 = cfg_rd(PCI_BAR(0)) & ~0xfu, bar1 = cfg_rd(PCI_BAR(1)) & ~0xfu;
    uint32_t bl = rc[RC_WIN0_BASE_LIMIT / 4];
    uint64_t win_cpu = (uint64_t)(rc[RC_WIN0_BASE_HI / 4] & 0xff) << 32 | (uint64_t)((bl & 0xfff0) >> 4) << 20;
    uint64_t win_pci = (uint64_t)rc[RC_WIN0_PCI_HI / 4] << 32 | rc[RC_WIN0_PCI_LO / 4];
    if (!win_cpu || bar0 < win_pci || bar1 < win_pci || bar0 == bar1)
        return -4;

    uint32_t cap = cfg_rd(PCI_CAP_PTR) & 0xfc;
    for (int guard = 0; cap && (cfg_rd(cap) & 0xff) != PCI_CAP_MSIX && guard < 48; guard++)
        cap = (cfg_rd(cap) >> 8) & 0xfc;
    if (!cap)
        return -5;
    uint32_t ctrl = cfg_rd(cap), table_at = cfg_rd(cap + 4);
    unsigned vectors = ((ctrl >> 16) & 0x7ff) + 1;
    if ((table_at & 7) != 0 || line >= vectors)
        return -6;                                          /* the table is expected in BAR0 */

    volatile uint32_t *table = map(win_cpu + (bar0 - win_pci) + (table_at & ~7u), vectors * 16);
    msix_cfg = map(win_cpu + (bar1 - win_pci) + RP1_MSIX_CFG_OFF, 0x1000);
    if ((void *)table == MAP_FAILED || (void *)msix_cfg == MAP_FAILED)
        return -7;

    /* memory decoding and bus mastering on, the legacy interrupt pin off */
    cfg_wr(PCI_COMMAND, (cfg_rd(PCI_COMMAND) & 0xffff) | 0x0406);
    rc[RC_CFG_COMMAND / 4] = (rc[RC_CFG_COMMAND / 4] & 0xffff) | 0x0006;
    if (doorbell_window())
        return -8;

    mip[MIP_INT_MASKL_HOST / 4] = 0;                        /* every message to the CPU ... */
    mip[MIP_INT_MASKH_HOST / 4] = 0;
    mip[MIP_INT_MASKL_VPU / 4] = 0xffffffff;                /* ... none to the VideoCore ... */
    mip[MIP_INT_MASKH_VPU / 4] = 0xffffffff;
    mip[MIP_INT_CFGL_HOST / 4] = 0xffffffff;                /* ... as edges */
    mip[MIP_INT_CFGH_HOST / 4] = 0xffffffff;

    int first = !(ctrl & (1u << 31));
    cfg_wr(cap, ctrl | 1u << 31 | 1u << 30);                /* MSI-X on, everything masked */
    for (unsigned i = 0; i < vectors; i++) {
        if (!first && i != line)
            continue;                                       /* other lines: as somebody left them */
        table[i * 4 + 0] = (uint32_t)MIP_DOORBELL_PCI;
        table[i * 4 + 1] = (uint32_t)(MIP_DOORBELL_PCI >> 32);
        table[i * 4 + 2] = i;                               /* the message: the line's number */
        table[i * 4 + 3] = 1;                               /* masked */
    }
    table[line * 4 + 3] = 0;
    msix_cfg[(RP1_SET + RP1_MSIX_CFG(line)) / 4] = MSIX_CFG_ENABLE | MSIX_CFG_IACK_EN;
    msix_cfg[(RP1_SET + RP1_MSIX_CFG(line)) / 4] = MSIX_CFG_IACK;
    cfg_wr(cap, (cfg_rd(cap) | 1u << 31) & ~(1u << 30));    /* mask-all off */
    return 160 + (int)line;
}

/* The driver has dealt with the device: RP1 may send the next message. */
void rp1_irq_ack(unsigned line)
{
    if (msix_cfg)
        msix_cfg[(RP1_SET + RP1_MSIX_CFG(line)) / 4] = MSIX_CFG_IACK;
}
