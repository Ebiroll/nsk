/*
 * The RK3588's NPU, the part Linux leaves to its power-domain, clock and
 * reset drivers: what the chip has, and switching a power domain on. For
 * devrocket (which shows the state) and user/nn/rocket/rocket.c (which runs
 * jobs). The including file maps cru and pmu.
 */
#ifndef ROCKET_POWER_H
#define ROCKET_POWER_H
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

/* ---- what the chip has (Linux: rk3588-base.dtsi, pm-domains.c, clk-rk3588.c) ---- */

#define CRU_BASE        0xfd7c0000UL
#define CRU_GATE(n)     ((0x800 + 4 * (n)) / 4)     /* a bit set: that clock is stopped */
#define CRU_RESET(n)    ((0xa00 + 4 * (n)) / 4)     /* a bit set: held in reset */
#define HIWORD(bits, on) (((uint32_t)(bits) << 16) | ((on) ? (bits) : 0))   /* the upper half says which bits to write */

#define PMU_BASE        0xfd8d8000UL
#define PMU_IDLE_REQ    (0x10c / 4)
#define PMU_IDLE_ACK    (0x118 / 4)
#define PMU_IDLE_ST     (0x120 / 4)
#define PMU_PWR         (0x14c / 4)     /* a bit set: that domain is asked to be off */
#define PMU_PWR_ST      (0x180 / 4)     /* a bit set: off */
#define PMU_MEM_PWR     (0x1a0 / 4)
#define PMU_CHAIN_ST    (0x1f0 / 4)     /* a bit set: on */
#define PMU_MEM_ST      (0x1f8 / 4)     /* a bit set: memories off */
#define PMU_REPAIR_ST   (0x290 / 4)     /* a bit set: on, memories repaired */

struct domain {
    const char *name;
    uint32_t pwr, status, mem, repair, req;     /* their bits in the registers above */
};
static const struct domain domains[] = {
    { "npu",    1u << 1, 1u << 1, 0,        0,       0       },    /* the supply's domain */
    { "nputop", 1u << 3, 0,       1u << 11, 1u << 2, 1u << 1 },
    { "npu1",   1u << 4, 0,       1u << 12, 1u << 3, 1u << 2 },
    { "npu2",   1u << 5, 0,       1u << 13, 1u << 4, 1u << 3 },
};
#define NDOMAINS (sizeof(domains) / sizeof(domains[0]))

/* hclk_npu_root, clk_npu_dsu0, pclk_npu_root; hclk_npu_cm0_root; then each
 * core's aclk and hclk. */
static const struct { unsigned con; uint32_t bits; } gates[] = {
    { 29, 1u << 0 | 1u << 1 | 1u << 4 }, { 30, 1u << 1 | 1u << 6 | 1u << 8 },
    { 27, 1u << 0 | 1u << 2 }, { 28, 1u << 0 | 1u << 2 },
};
#define NGATES (sizeof(gates) / sizeof(gates[0]))

struct core_desc { uint64_t pc; int irq; unsigned reset_con; uint32_t reset_bits; unsigned domain; };
static const struct core_desc descs[] = {       /* srst_a and srst_h */
    { 0xfdab0000, 32 + 110, 30, 1u << 6 | 1u << 8, 1 },
    { 0xfdac0000, 32 + 111, 27, 1u << 0 | 1u << 2, 2 },
    { 0xfdad0000, 32 + 112, 28, 1u << 0 | 1u << 2, 3 },
};
#define NCORES (sizeof(descs) / sizeof(descs[0]))
#define PC_VERSION      0
#define PC_VERSION_NUM  1

static volatile uint32_t *cru, *pmu;

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

/* Wait until (reg & mask) == want; 0, or -1 after 100 ms. */
static int wait_for(unsigned reg, uint32_t mask, uint32_t want)
{
    for (uint64_t t0 = now_us(); (pmu[reg] & mask) != want;)
        if (now_us() - t0 > 100000)
            return -1;
    return 0;
}

static int is_on(const struct domain *d)
{
    if (d->repair)
        return (pmu[PMU_REPAIR_ST] & d->repair) != 0;
    return !(pmu[PMU_PWR_ST] & d->status);
}

__attribute__((unused)) static void show_state(const char *when)
{
    printf("rocket: %s: PMU pwr %08x status %08x repair %08x mem %08x chain %08x idle req %08x ack %08x st %08x\n",
           when, pmu[PMU_PWR], pmu[PMU_PWR_ST], pmu[PMU_REPAIR_ST], pmu[PMU_MEM_ST], pmu[PMU_CHAIN_ST],
           pmu[PMU_IDLE_REQ], pmu[PMU_IDLE_ACK], pmu[PMU_IDLE_ST]);
    printf("rocket: %s: clock gates 27 %04x, 28 %04x, 29 %04x, 30 %04x; resets 27 %04x, 28 %04x, 30 %04x\n", when,
           cru[CRU_GATE(27)] & 0xffff, cru[CRU_GATE(28)] & 0xffff, cru[CRU_GATE(29)] & 0xffff,
           cru[CRU_GATE(30)] & 0xffff, cru[CRU_RESET(27)] & 0xffff, cru[CRU_RESET(28)] & 0xffff,
           cru[CRU_RESET(30)] & 0xffff);
    for (unsigned i = 0; i < NDOMAINS; i++)
        printf("rocket: %s: domain %-6s %s\n", when, domains[i].name, is_on(&domains[i]) ? "on" : "off");
}

/* Linux: rockchip_pd_power(), power on. NULL, or what did not happen. */
static const char *power_on(const struct domain *d)
{
    if (!is_on(d)) {
        int mem_was_on = d->mem && !(pmu[PMU_MEM_ST] & d->mem);

        pmu[PMU_PWR] = HIWORD(d->pwr, 0);
        __asm__ volatile("dsb sy" ::: "memory");
        if (mem_was_on) {
            /* The memories kept power while the logic was off: switch them
             * off and on once the logic is up, so that they get repaired. */
            if (wait_for(PMU_CHAIN_ST, d->mem, d->mem))
                return "its power switches did not close";
            usleep(20);
            pmu[PMU_MEM_PWR] = HIWORD(d->pwr, 1);
            if (wait_for(PMU_MEM_ST, d->mem, d->mem))
                return "its memories did not switch off";
            pmu[PMU_MEM_PWR] = HIWORD(d->pwr, 0);
            if (wait_for(PMU_MEM_ST, d->mem, 0))
                return "its memories did not switch on";
        }
        if (d->repair ? wait_for(PMU_REPAIR_ST, d->repair, d->repair) : wait_for(PMU_PWR_ST, d->status, 0))
            return d->repair ? "it did not come on" : "it did not come on (is its supply, vdd_npu_s0, on?)";
    }
    if (d->req) {                               /* let its bus out of idle */
        pmu[PMU_IDLE_REQ] = HIWORD(d->req, 0);
        __asm__ volatile("dsb sy" ::: "memory");
        if (wait_for(PMU_IDLE_ACK, d->req, 0) || wait_for(PMU_IDLE_ST, d->req, 0))
            return "its bus did not leave idle";
    }
    return 0;
}

#endif
