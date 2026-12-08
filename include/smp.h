#pragma once

#define MAX_CPUS 4
#define KSTACK_SHIFT 14
#define RESCHED_SGI 1

#ifndef __ASSEMBLER__
#include <stdint.h>

struct cpu {
    struct thread *running;
    uint64_t ttbr0, timer_compare;
    unsigned gic_target;
    unsigned quiesce;
    int fp_loaded, stepping;
    struct thread *handoff;         /* run this one next, straight from a message: see hand_off() */
    int quiet;                      /* the last switch was a hand-off: no need to tell the peers */
};

extern struct cpu cpus[MAX_CPUS];
extern unsigned online_cpus;         /* runmask, fixed before the scheduler starts */

static inline unsigned cpu_id(void)
{
    uint64_t id;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(id));
    return (unsigned)id;
}

static inline struct cpu *this_cpu(void) { return &cpus[cpu_id()]; }

void smp_start(const void *dtb, int firmware_el);
long psci_power(int off);       /* PSCI SYSTEM_RESET or SYSTEM_OFF; returns -ENOSYS if there is none */
void kernel_lock(void);
void kernel_unlock(void);
#endif
