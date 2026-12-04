/* GICv2 / GIC-400 distributor and banked CPU interfaces. */
#include "kernel.h"

#define GICD_CTLR       0x000
#define GICD_TYPER      0x004
#define GICD_ISENABLER  0x100
#define GICD_ICENABLER  0x180
#define GICD_ICPENDR    0x280
#define GICD_IPRIORITYR 0x400
#define GICD_ITARGETSR  0x800
#define GICD_ICFGR      0xc00

#define GICC_CTLR       0x00
#define GICC_PMR        0x04
#define GICC_BPR        0x08
#define GICC_IAR        0x0c
#define GICC_EOIR       0x10

static int nirqs;

int gic_num_irqs(void) { return nirqs; }

void gic_init(void)
{
    nirqs = (int)(32 * ((mmio_r32(GICD_BASE + GICD_TYPER) & 0x1f) + 1));
    if (nirqs > MAX_IRQS)
        nirqs = MAX_IRQS;

    mmio_w32(GICD_BASE + GICD_CTLR, 0);
    for (int i = 32; i < nirqs; i += 32) {
        mmio_w32(GICD_BASE + GICD_ICENABLER + i / 8, 0xffffffff);
        mmio_w32(GICD_BASE + GICD_ICPENDR + i / 8, 0xffffffff);
    }
    for (int i = 32; i < nirqs; i += 4)
        mmio_w32(GICD_BASE + GICD_IPRIORITYR + i, 0xa0a0a0a0);
    uint32_t boot_target = mmio_r32(GICD_BASE + GICD_ITARGETSR) & 0xff;
    for (int i = 32; i < nirqs; i += 4)
        mmio_w32(GICD_BASE + GICD_ITARGETSR + i, boot_target * 0x01010101);
    for (int i = 32; i < nirqs; i += 16)
        mmio_w32(GICD_BASE + GICD_ICFGR + i / 4, 0);            /* level triggered */
    mmio_w32(GICD_BASE + GICD_CTLR, 1);

    gic_cpu_init();
}

void gic_cpu_init(void)
{
    this_cpu()->gic_target = mmio_r32(GICD_BASE + GICD_ITARGETSR) & 0xff;
    mmio_w32(GICD_BASE + GICD_ICENABLER, 0xffff0000);
    mmio_w32(GICD_BASE + GICD_ICPENDR, 0xffff0000);
    for (int i = 0; i < 32; i += 4)
        mmio_w32(GICD_BASE + GICD_IPRIORITYR + i, 0xa0a0a0a0);
    gic_enable(RESCHED_SGI);
    mmio_w32(GICC_BASE + GICC_PMR, 0xff);
    mmio_w32(GICC_BASE + GICC_BPR, 0);
    mmio_w32(GICC_BASE + GICC_CTLR, 1);
}

/* Edge or level triggered, for a shared peripheral interrupt. */
void gic_set_edge(int id, int edge)
{
    uint64_t r = GICD_BASE + GICD_ICFGR + (uint64_t)(id / 16) * 4;
    uint32_t bit = 2u << ((id % 16) * 2);
    mmio_w32(r, edge ? mmio_r32(r) | bit : mmio_r32(r) & ~bit);
}

void gic_enable(int id)
{
    mmio_w32(GICD_BASE + GICD_ISENABLER + (id / 32) * 4, 1u << (id % 32));
}

void gic_disable(int id)
{
    mmio_w32(GICD_BASE + GICD_ICENABLER + (id / 32) * 4, 1u << (id % 32));
}

uint32_t gic_ack(void)       { return mmio_r32(GICC_BASE + GICC_IAR); }
void gic_eoi(uint32_t iar)   { mmio_w32(GICC_BASE + GICC_EOIR, iar); }

void gic_resched(unsigned targets)
{
    __asm__ volatile("dsb ishst" ::: "memory");
    mmio_w32(GICD_BASE + 0xf00, (targets << 16) | RESCHED_SGI);
}
