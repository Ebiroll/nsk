/* GICv2 / GIC-400 distributor and banked CPU interfaces, or, when the
 * board defines GICR_BASE, a GICv3 (GIC-500/600): distributor, one
 * redistributor per CPU and the system-register CPU interface. */
#include "kernel.h"

#define GICD_CTLR       0x000
#define GICD_TYPER      0x004
#define GICD_ISENABLER  0x100
#define GICD_ICENABLER  0x180
#define GICD_ICPENDR    0x280
#define GICD_IPRIORITYR 0x400
#define GICD_ITARGETSR  0x800
#define GICD_ICFGR      0xc00

#ifndef GICR_BASE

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

#else /* GICv3 */

#define GICD_IGROUPR    0x080
#define GICD_IROUTER    0x6000
#define CTLR_ARE        (1u << 4)       /* affinity routing (ARE_NS seen from non-secure) */
#define GICD_RWP        (1u << 31)

#define GICR_CTLR       0x00
#define GICR_TYPER      0x08
#define GICR_WAKER      0x14
#define GICR_SGI        0x10000         /* SGI/PPI frame: GICD layout for interrupts 0-31 */
#define GICR_RWP        (1u << 3)

#define mmio_r64(a)     (*(volatile uint64_t *)((uintptr_t)(a) + kva_off))
#define mmio_w64(a, v)  (*(volatile uint64_t *)((uintptr_t)(a) + kva_off) = (v))

static int nirqs;
static uint64_t rd_base[MAX_CPUS];      /* each CPU's redistributor (physical) */
static uint64_t sgi_route[MAX_CPUS];    /* each CPU's affinity, as ICC_SGI1R_EL1 wants it */

int gic_num_irqs(void) { return nirqs; }

static uint64_t mpidr(void)
{
    uint64_t m;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(m));
    return m;
}

static void wait_rwp(uint64_t reg, uint32_t bit)
{
    for (int i = 0; i < 1000000 && (mmio_r32(reg) & bit); i++)
        ;
}

/* Walk the redistributor frames for the one whose affinity is this CPU's. */
static uint64_t find_rd(uint64_t mp)
{
    uint32_t aff = (uint32_t)(((mp >> 8) & 0xff000000) | (mp & 0xffffff));
    for (uint64_t rd = GICR_BASE; rd < GICR_BASE + GICR_SIZE; ) {
        uint64_t typer = mmio_r64(rd + GICR_TYPER);
        if ((uint32_t)(typer >> 32) == aff)
            return rd;
        if (typer & (1u << 4))                  /* Last */
            break;
        rd += typer & (1u << 1) ? 0x40000 : 0x20000;   /* VLPIS: two more frames */
    }
    return 0;
}

void gic_init(void)
{
    nirqs = (int)(32 * ((mmio_r32(GICD_BASE + GICD_TYPER) & 0x1f) + 1));
    if (nirqs > MAX_IRQS)
        nirqs = MAX_IRQS;

    mmio_w32(GICD_BASE + GICD_CTLR, 0);
    wait_rwp(GICD_BASE + GICD_CTLR, GICD_RWP);
    mmio_w32(GICD_BASE + GICD_CTLR, CTLR_ARE);
    wait_rwp(GICD_BASE + GICD_CTLR, GICD_RWP);
    /* Group 1, so they come as IRQs to ICC_IAR1 (read-only from the
     * non-secure side when firmware runs a secure world: it did this). */
    for (int i = 32; i < nirqs; i += 32) {
        mmio_w32(GICD_BASE + GICD_IGROUPR + i / 8, 0xffffffff);
        mmio_w32(GICD_BASE + GICD_ICENABLER + i / 8, 0xffffffff);
        mmio_w32(GICD_BASE + GICD_ICPENDR + i / 8, 0xffffffff);
    }
    for (int i = 32; i < nirqs; i += 4)
        mmio_w32(GICD_BASE + GICD_IPRIORITYR + i, 0xa0a0a0a0);
    for (int i = 32; i < nirqs; i += 16)
        mmio_w32(GICD_BASE + GICD_ICFGR + i / 4, 0);            /* level triggered */
    uint64_t mp = mpidr();                                      /* all to the boot CPU */
    uint64_t route = (mp & 0xffffff) | ((mp >> 32 & 0xff) << 32);
    for (int i = 32; i < nirqs; i++)
        mmio_w64(GICD_BASE + GICD_IROUTER + (uint64_t)i * 8, route);
    mmio_w32(GICD_BASE + GICD_CTLR, CTLR_ARE | 3);              /* + Group 1 (and 0) on */
    wait_rwp(GICD_BASE + GICD_CTLR, GICD_RWP);

    gic_cpu_init();
}

void gic_cpu_init(void)
{
    unsigned id = cpu_id();
    uint64_t mp = mpidr(), rd = find_rd(mp);
    if (!rd) {
        kprintf("gic     : no redistributor for MPIDR %lx\n", mp);
        return;
    }
    rd_base[id] = rd;
    sgi_route[id] = ((mp >> 32 & 0xff) << 48) | ((mp >> 16 & 0xff) << 32) |
                    ((mp >> 8 & 0xff) << 16) | (1u << (mp & 0xf));
    this_cpu()->gic_target = 1u << id;          /* gic_resched() turns it into an affinity */

    mmio_w32(rd + GICR_WAKER, mmio_r32(rd + GICR_WAKER) & ~2u);    /* ProcessorSleep off */
    for (int i = 0; i < 1000000 && (mmio_r32(rd + GICR_WAKER) & 4); i++)
        ;                                       /* ChildrenAsleep */
    uint64_t sgi = rd + GICR_SGI;
    mmio_w32(sgi + GICD_IGROUPR, 0xffffffff);
    mmio_w32(sgi + GICD_ICENABLER, 0xffff0000);
    mmio_w32(sgi + GICD_ICPENDR, 0xffff0000);
    for (int i = 0; i < 32; i += 4)
        mmio_w32(sgi + GICD_IPRIORITYR + i, 0xa0a0a0a0);
    wait_rwp(rd + GICR_CTLR, GICR_RWP);
    gic_enable(RESCHED_SGI);

    uint64_t sre;
    __asm__ volatile("mrs %0, icc_sre_el1" : "=r"(sre));
    __asm__ volatile("msr icc_sre_el1, %0; isb" :: "r"(sre | 7));  /* SRE, DFB, DIB */
    __asm__ volatile("msr icc_pmr_el1, %0" :: "r"(0xffUL));
    __asm__ volatile("msr icc_bpr1_el1, xzr");
    __asm__ volatile("msr icc_ctlr_el1, xzr");                     /* EOI also deactivates */
    __asm__ volatile("msr icc_igrpen1_el1, %0; isb" :: "r"(1UL));
}

/* Edge or level triggered, for a shared peripheral interrupt. */
void gic_set_edge(int id, int edge)
{
    uint64_t r = GICD_BASE + GICD_ICFGR + (uint64_t)(id / 16) * 4;
    uint32_t bit = 2u << ((id % 16) * 2);
    mmio_w32(r, edge ? mmio_r32(r) | bit : mmio_r32(r) & ~bit);
}

/* SGIs and PPIs are this CPU's, in its redistributor; SPIs are shared. */
void gic_enable(int id)
{
    uint64_t base = id < 32 ? rd_base[cpu_id()] + GICR_SGI : GICD_BASE;
    mmio_w32(base + GICD_ISENABLER + (id / 32) * 4, 1u << (id % 32));
}

void gic_disable(int id)
{
    if (id < 32) {
        uint64_t rd = rd_base[cpu_id()];
        mmio_w32(rd + GICR_SGI + GICD_ICENABLER, 1u << id);
        wait_rwp(rd + GICR_CTLR, GICR_RWP);
    } else {
        mmio_w32(GICD_BASE + GICD_ICENABLER + (id / 32) * 4, 1u << (id % 32));
        wait_rwp(GICD_BASE + GICD_CTLR, GICD_RWP);
    }
}

uint32_t gic_ack(void)
{
    uint64_t iar;
    __asm__ volatile("mrs %0, icc_iar1_el1" : "=r"(iar));
    return (uint32_t)iar;
}

void gic_eoi(uint32_t iar)
{
    __asm__ volatile("msr icc_eoir1_el1, %0" :: "r"((uint64_t)iar));
}

/* targets: a bit per logical CPU (see gic_cpu_init). */
void gic_resched(unsigned targets)
{
    __asm__ volatile("dsb ishst" ::: "memory");
    for (unsigned i = 0; i < MAX_CPUS; i++)
        if (targets & (1u << i))
            __asm__ volatile("msr icc_sgi1r_el1, %0" :: "r"(sgi_route[i] | ((uint64_t)RESCHED_SGI << 24)));
    __asm__ volatile("isb");
}

#endif
