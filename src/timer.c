/* ARM generic timer, EL1 physical timer (CNTP), periodic tick. */
#include "kernel.h"

static uint64_t freq, period, boot_cnt;

uint64_t timer_freq(void) { return freq; }

static inline uint64_t cntpct(void)
{
    uint64_t v;
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

uint64_t timer_count(void) { return cntpct(); }

void timer_init(void)
{
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    period = freq / TICK_HZ;
    boot_cnt = cntpct();
    timer_cpu_init();
}

void timer_cpu_init(void)
{
    this_cpu()->timer_compare = cntpct() + period;
    __asm__ volatile("msr cntp_cval_el0, %0" :: "r"(this_cpu()->timer_compare));
    __asm__ volatile("msr cntp_ctl_el0, %0" :: "r"(1UL));
    gic_enable(TIMER_IRQ);
}

/* Called from the tick interrupt. Uses absolute compare values so the tick
 * does not drift with interrupt latency. */
void timer_rearm(void)
{
    uint64_t now = cntpct();
    do
        this_cpu()->timer_compare += period;
    while (this_cpu()->timer_compare <= now);
    __asm__ volatile("msr cntp_cval_el0, %0" :: "r"(this_cpu()->timer_compare));
}

/* Ticks since boot from the counter itself, so a late interrupt never
 * loses time: sleepers still wake at the right moment. */
uint64_t timer_ticks(void)
{
    return (cntpct() - boot_cnt) / period;
}

uint64_t timer_ns(void)
{
    uint64_t c = cntpct();
    return (c / freq) * 1000000000ULL + ((c % freq) * 1000000000ULL) / freq;
}
