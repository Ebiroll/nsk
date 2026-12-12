/*
 * devrknpu: the second driver of the NPU of Rockchip's RK3588 (the ROCK 5B),
 * the one for Rockchip's own RKNN runtime (librknnrt.so, loaded into an NSK
 * program by user/solib; see docs/RKNN.md). It serves /dev/rknpu.
 *
 * devrocket is the first: it serves NSK's own net_run --use_npu and is not
 * touched by this one. The two are the same towards the hardware (power,
 * reset, the IOMMUs, the interrupts: that part is devrocket's code, copied)
 * and differ in what a job is:
 *
 *   devrocket   a submit is a list of single tasks, the driver starts each
 *               and spreads them over the cores (Linux: drivers/accel/rocket)
 *   devrknpu    a job gives each core a chain of tasks that the core's
 *               program counter unit walks by itself; one interrupt at the
 *               end of the chain (Linux: the vendor driver, drivers/rknpu
 *               in Rockchip's kernel, rknpu_job.c, "PC" mode)
 *
 * Only one of them can have the NPU: this one does not start while
 * /dev/rocket is there ("slay devrocket" first; "runio devrocket" brings it
 * back after "slay devrknpu").
 *
 * Programs' requests: user/solib/rknpu_msg.h. Memory is as with devrocket:
 * a program takes DMA memory itself and asks for an NPU address for it; the
 * NPU reaches nothing else. All programs share one NPU address space, and a
 * job waits until it has ended: programs take turns.
 *
 *   arg0: cores to use, 1 to 3 (0: all three)
 *   arg1: 1: poll for the end of a job instead of taking interrupts
 *         2: no IOMMUs: programs get physical addresses
 *         3: both
 */
#ifdef __USAGE
%C - the driver of the RK3588's NPU for Rockchip's RKNN runtime; serves /dev/rknpu

runio %C [cores [mode]]
    cores   1 to 3 (default: all three)
    mode    1: polling in place of interrupts; 2: no IOMMUs (physical
            addresses); 3: both

It takes the place of devrocket: "slay devrocket" first.
"cat /dev/rknpu" shows the cores and what they have run.
"runio rknn_load --model <file.rknn> --run" runs a model through it.
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>
#include "neutrino.h"
#include "iomsg.h"
#include "nn/rocket/rocket_power.h"
#include "solib/rknpu_msg.h"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "nn/rocket/mesa/rkt_registers.h"
#pragma GCC diagnostic pop

static struct rocket_info stats;

static unsigned long jobs_run, jobs_failed;

#define PULSE_NPU       1

/* ---- the IOMMUs (Linux: drivers/iommu/rockchip-iommu.c, the "v2" format) ----
 *
 * Each core has one in front of it (core 0 two, for its two bus masters).
 * An address the NPU uses is looked up in two steps, 10 bits each, then 12
 * bits within the page: a directory of 1024 entries pointing to tables of
 * 1024 pages. All cores share one directory here, as they share one in
 * Linux while they work for the same open file. */
#define RK_MMU_DTE_ADDR         0x00
#define RK_MMU_STATUS           0x04
#define RK_MMU_COMMAND          0x08
#define RK_MMU_PAGE_FAULT_ADDR  0x0c
#define RK_MMU_INT_CLEAR        0x18
#define RK_MMU_INT_MASK         0x1c
#define RK_MMU_INT_STATUS       0x20
#define RK_MMU_AUTO_GATING      0x24
#define RK_MMU_STATUS_PAGING_ENABLED    (1u << 0)
#define RK_MMU_STATUS_PAGE_FAULT_ACTIVE (1u << 1)
#define RK_MMU_STATUS_PAGE_FAULT_IS_WRITE (1u << 5)
#define RK_MMU_CMD_ENABLE_PAGING    0
#define RK_MMU_CMD_ZAP_CACHE        4
#define RK_MMU_CMD_PAGE_FAULT_DONE  5
#define RK_MMU_CMD_FORCE_RESET      6
#define RK_MMU_IRQ_MASK             3u          /* page fault, bus error */
#define DISABLE_FETCH_DTE_TIME_LIMIT (1u << 31)
#define RK_PTE_READABLE (1u << 1)
#define RK_PTE_WRITABLE (1u << 2)
#define RK_VALID        (1u << 0)

#define IOVA_BASE       0x10000000u     /* where the NPU's addresses start: nothing at 0 */
#define NTABLES         96              /* page tables: 4 MiB of addresses each, 384 MiB */

static const unsigned mmu_at[NCORES][2] = { { 0x9000, 0xa000 }, { 0xa000, 0 }, { 0xa000, 0 } };

struct npu_core {
    volatile uint32_t *regs;            /* pc, cna at 0x1000, core at 0x3000, the IOMMUs */
    int      on, busy, irq_id;
    uint32_t regcmd;                    /* what it is running */
    uint64_t started;
};
static struct npu_core cores[NCORES];
static unsigned ncores;                 /* cores[0..ncores) are on */
static struct { int cores, poll, no_iommu; } options = { NCORES, 0, 0 };
static char open_error[120];
static int irq_chid = -1, irq_coid = -1;

static uint32_t *directory, *tables;    /* the IOMMUs' directory and its page tables */
static uint64_t directory_phys, tables_phys;
static uint32_t iova_next = IOVA_BASE;
static unsigned iova_live;              /* buffers that have addresses */

static inline uint32_t rd(const struct npu_core *c, unsigned reg) { return c->regs[reg / 4]; }
static inline void wr(const struct npu_core *c, unsigned reg, uint32_t value) { c->regs[reg / 4] = value; }

static uint64_t clock_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

/* A physical address as a directory or page entry holds it: bits 39..32
 * are folded into bits 11..4 (rk_mk_dte_v2()). */
static uint32_t mmu_entry(uint64_t phys, uint32_t flags)
{
    return (uint32_t)(phys & 0xfffff000u) | (uint32_t)((phys >> 32) & 0xf) << 8 | (uint32_t)((phys >> 36) & 0xf) << 4 |
           flags | RK_VALID;
}

static const char *mmu_setup(void)
{
    void *p = nsk_dma_alloc(4096 * (1 + NTABLES), &directory_phys);     /* uncached: the IOMMUs read it */
    if (p == MAP_FAILED)
        return "no memory for the IOMMU's page tables";
    directory = p;
    tables = directory + 1024;
    tables_phys = directory_phys + 4096;
    memset(directory, 0, 4096 * (1 + NTABLES));
    for (unsigned t = 0; t < NTABLES; t++)
        directory[(IOVA_BASE >> 22) + t] = mmu_entry(tables_phys + 4096ull * t, 0);
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

/* Linux: rk_iommu_enable(). The core has just been reset, so nothing is
 * in flight and there is no need to stall it first. */
static const char *mmu_enable(const struct npu_core *c, unsigned core)
{
    for (int k = 0; k < 2 && (k == 0 || mmu_at[core][k]); k++) {
        unsigned m = mmu_at[core][k];
        wr(c, m + RK_MMU_COMMAND, RK_MMU_CMD_FORCE_RESET);
        for (uint64_t t0 = clock_us(); rd(c, m + RK_MMU_DTE_ADDR) != 0;)
            if (clock_us() - t0 > 100000)
                return "an IOMMU did not reset";
        wr(c, m + RK_MMU_DTE_ADDR, mmu_entry(directory_phys, 0) & ~RK_VALID);
        wr(c, m + RK_MMU_COMMAND, RK_MMU_CMD_ZAP_CACHE);
        wr(c, m + RK_MMU_INT_MASK, RK_MMU_IRQ_MASK);
        wr(c, m + RK_MMU_AUTO_GATING, rd(c, m + RK_MMU_AUTO_GATING) | DISABLE_FETCH_DTE_TIME_LIMIT);
        wr(c, m + RK_MMU_COMMAND, RK_MMU_CMD_ENABLE_PAGING);
        for (uint64_t t0 = clock_us(); !(rd(c, m + RK_MMU_STATUS) & RK_MMU_STATUS_PAGING_ENABLED);)
            if (clock_us() - t0 > 100000)
                return "an IOMMU did not start translating";
    }
    return 0;
}

static void mmu_zap(void)
{
    for (unsigned i = 0; i < ncores; i++)
        for (int k = 0; k < 2 && (k == 0 || mmu_at[i][k]); k++)
            wr(&cores[i], mmu_at[i][k] + RK_MMU_COMMAND, RK_MMU_CMD_ZAP_CACHE);
}

/* Give `size` bytes at phys an address for the NPU. 0: none left. An
 * unmapped page follows each buffer, so that an NPU running past the end
 * of one faults instead of writing into the next. */
static uint32_t mmu_map(uint64_t phys, unsigned size)
{
    unsigned pages = (size + 4095) / 4096;
    if (!iova_live)
        iova_next = IOVA_BASE;          /* all given back: start over */
    if (!pages || (uint64_t)(iova_next - IOVA_BASE) / 4096 + pages + 1 > NTABLES * 1024u)
        return 0;
    uint32_t iova = iova_next, first = (iova - IOVA_BASE) / 4096;
    for (unsigned i = 0; i < pages; i++)
        tables[first + i] = mmu_entry(phys + 4096ull * i, RK_PTE_READABLE | RK_PTE_WRITABLE);
    __asm__ volatile("dsb sy" ::: "memory");
    iova_next += (pages + 1) * 4096;
    iova_live++;
    return iova;
}

static void mmu_unmap(uint32_t iova, unsigned size)
{
    unsigned pages = (size + 4095) / 4096, first = (iova - IOVA_BASE) / 4096;
    for (unsigned i = 0; i < pages; i++)
        tables[first + i] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    mmu_zap();
    iova_live--;
}

/* ---- power, reset, interrupts ---- */

static void core_reset(unsigned core)   /* Linux: rocket_core_reset() */
{
    const struct core_desc *d = &descs[core];
    cru[CRU_RESET(d->reset_con)] = HIWORD(d->reset_bits, 1);
    usleep(10);
    cru[CRU_RESET(d->reset_con)] = HIWORD(d->reset_bits, 0);
    usleep(10);
    if (!options.no_iommu && cores[core].regs && directory)
        mmu_enable(&cores[core], core); /* the reset switched its IOMMUs off too */
}

static const char *npu_open(void)
{
    const char *bad;
    cru = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, CRU_BASE);
    pmu = mmap_device_memory(0, 0x400, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, PMU_BASE);
    if ((void *)cru == MAP_FAILED || (void *)pmu == MAP_FAILED)
        return "cannot map the clock and power registers (start the program with runio)";
    if (!options.no_iommu && (bad = mmu_setup()))
        return bad;
    if (!options.poll) {
        irq_chid = ChannelCreate(0);
        irq_coid = irq_chid < 0 ? -1 : ConnectAttach(0, 0, irq_chid, 0, 0);
        if (irq_coid < 0)
            return "cannot make a channel for the NPU's interrupts";
    }

    for (unsigned i = 0; i < NGATES; i++)
        cru[CRU_GATE(gates[i].con)] = HIWORD(gates[i].bits, 0);
    if ((bad = power_on(&domains[0]))) {            /* the supply's domain */
        snprintf(open_error, sizeof(open_error), "power domain %s: %s", domains[0].name, bad);
        return open_error;
    }
    for (unsigned i = 0; i < (unsigned)options.cores; i++) {
        struct npu_core *c = &cores[i];
        if ((bad = power_on(&domains[descs[i].domain]))) {
            snprintf(open_error, sizeof(open_error), "power domain %s: %s", domains[descs[i].domain].name, bad);
            break;
        }
        core_reset(i);
        c->regs = mmap_device_memory(0, 0xb000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, descs[i].pc);
        if ((void *)c->regs == MAP_FAILED) {
            bad = "cannot map a core's registers";
            break;
        }
        if (!rd(c, REG_PC_VERSION)) {
            bad = "a core's version register reads 0";
            break;
        }
        if (options.no_iommu) {
            if ((rd(c, mmu_at[i][0] + RK_MMU_STATUS)) & RK_MMU_STATUS_PAGING_ENABLED) {
                bad = "a core's IOMMU is translating addresses: something else has set it up";
                break;
            }
        } else if ((bad = mmu_enable(c, i))) {
            break;
        }
        if (!options.poll) {
            struct sigevent ev;
            SIGEV_PULSE_INIT(&ev, irq_coid, 21, PULSE_NPU, (int)i);
            c->irq_id = InterruptAttachEvent(descs[i].irq, &ev, 0);
            if (c->irq_id < 0) {
                bad = "cannot attach a core's interrupt";
                break;
            }
        }
        c->on = 1;
        ncores = i + 1;
    }
    if (!ncores)                        /* with fewer cores than asked for it still works */
        return bad ? bad : "no NPU core could be used";
    stats.version = rd(&cores[0], REG_PC_VERSION) + (rd(&cores[0], REG_PC_VERSION_NUM) & 0xffff);
    stats.cores = ncores;
    stats.iommu = !options.no_iommu;
    stats.interrupts = !options.poll;
    if (bad)
        printf("rknpu: %s: going on with %u core%s\n", bad, ncores, ncores == 1 ? "" : "s");
    return 0;
}

/* ---- running jobs (the vendor driver: rknpu_job.c) ---- */

/* The program counter unit's registers, by the vendor driver's names
 * (rknpu_ioctl.h), and what it knows of the RK3588 (rknpu_drv.c). */
#define PC_OP_EN            0x08
#define PC_DATA_ADDR        0x10
#define PC_DATA_AMOUNT      0x14
#define INT_MASK            0x20
#define INT_CLEAR           0x24
#define INT_STATUS          0x28
#define INT_RAW_STATUS      0x2c
#define PC_TASK_CONTROL     0x30
#define PC_DMA_BASE_ADDR    0x34
#define PC_TASK_STATUS      0x3c
#define CNA_S_POINTER       0x1004
#define CORE_S_POINTER      0x3004
#define INT_CLEAR_ALL       0x1ffff
#define INT_DMA_ERRORS      (PC_INTERRUPT_RAW_STATUS_DMA_READ_ERROR | PC_INTERRUPT_RAW_STATUS_DMA_WRITE_ERROR)
#define DATA_EXTRA_AMOUNT   4           /* RKNPU_PC_DATA_EXTRA_AMOUNT */
#define DATA_AMOUNT_SCALE   2           /* pc_data_amount_scale */
#define TASK_NUMBER_BITS    12          /* pc_task_number_bits */
#define DEFAULT_TIMEOUT_MS  6000

/* Each unit has two interrupt bits (its two register groups); either one
 * stands for the unit. rknpu_fuzz_status(). */
static uint32_t fuzz_status(uint32_t status)
{
    uint32_t fuzz = 0;
    for (uint32_t pair = 0x3; pair <= 0xc00; pair <<= 2)
        if (status & pair)
            fuzz |= pair;
    return fuzz;
}

/* Give core `index` its chain of tasks: rknpu_job_subcore_commit() and
 * rknpu_job_subcore_commit_pc(), write for write. */
static void core_start(unsigned index, const struct rknpu_run *run)
{
    struct npu_core *c = &cores[index];
    const struct rknpu_core_run *r = &run->core[index];
    int pp = (run->flags & RKNPU_RUN_PINGPONG) != 0;

    wr(c, PC_DATA_ADDR, 0x1);
    wr(c, CNA_S_POINTER, 0xe + 0x10000000u * index);
    wr(c, CORE_S_POINTER, 0xe + 0x10000000u * index);
    wr(c, PC_DATA_ADDR, r->regcmd);
    wr(c, PC_DATA_AMOUNT, (r->amount + DATA_EXTRA_AMOUNT + DATA_AMOUNT_SCALE - 1) / DATA_AMOUNT_SCALE - 1);
    wr(c, INT_MASK, r->int_mask);
    wr(c, INT_CLEAR, r->int_clear);
    wr(c, PC_TASK_CONTROL, ((0x6u | (unsigned)pp) << TASK_NUMBER_BITS) | r->tasks);
    wr(c, PC_DMA_BASE_ADDR, run->task_base);
    __asm__ volatile("dsb sy" ::: "memory");
    c->busy = 1;
    c->regcmd = r->regcmd;
    c->started = clock_us();
    wr(c, PC_OP_EN, 0x1);
    wr(c, PC_OP_EN, 0x0);
}

/* Has core `index` ended its chain? 0: not yet. 1: yes. -1: it cannot go
 * on, and *why says how. rknpu_irq_handler(), and the IOMMU's handler. */
static int core_service(unsigned index, struct rknpu_run *run, const char **why)
{
    static char text[140];
    struct npu_core *c = &cores[index];
    struct rknpu_core_run *r = &run->core[index];
    uint32_t status = rd(c, INT_STATUS), raw = rd(c, INT_RAW_STATUS);
    int done = 0;

    if (!options.no_iommu) {
        for (int k = 0; k < 2 && (k == 0 || mmu_at[index][k]); k++) {
            unsigned m = mmu_at[index][k];
            uint32_t fault = rd(c, m + RK_MMU_INT_STATUS);
            if (!fault)
                continue;
            uint32_t state = rd(c, m + RK_MMU_STATUS), at = rd(c, m + RK_MMU_PAGE_FAULT_ADDR);
            snprintf(text, sizeof(text), "core %u %s address %08x, which is no memory object of this program (task %u of its chain)",
                     index, fault & 2 ? "got a bus error at" : state & RK_MMU_STATUS_PAGE_FAULT_IS_WRITE ?
                     "wrote to" : "read from", at, rd(c, PC_TASK_STATUS) & RKNPU_RUN_MAX_TASKS);
            wr(c, m + RK_MMU_COMMAND, RK_MMU_CMD_ZAP_CACHE);
            wr(c, m + RK_MMU_COMMAND, RK_MMU_CMD_PAGE_FAULT_DONE);
            wr(c, m + RK_MMU_INT_CLEAR, fault);
            stats.faults++;
            *why = text;
            done = -1;
        }
    }
    if (done == 0 && (raw & INT_DMA_ERRORS)) {
        snprintf(text, sizeof(text), "core %u reports a memory %s error (status %08x, task %u of its chain)", index,
                 raw & PC_INTERRUPT_RAW_STATUS_DMA_READ_ERROR ? "read" : "write", raw,
                 rd(c, PC_TASK_STATUS) & RKNPU_RUN_MAX_TASKS);
        *why = text;
        done = -1;
    }
    if (done == 0 && r->int_mask && fuzz_status(status) == r->int_mask)
        done = 1;
    if (done == 0 && !status)
        return 0;                       /* still at work */
    r->int_status = status;
    r->task_counter = rd(c, PC_TASK_STATUS) & RKNPU_RUN_MAX_TASKS;
    wr(c, INT_CLEAR, INT_CLEAR_ALL);    /* (also when it is some other unit's: the driver does the same) */
    if (!done)
        return 0;
    stats.task_us += clock_us() - c->started;
    c->busy = 0;
    if (done > 0) {
        stats.tasks_run += r->tasks;
        stats.core_tasks[index] += r->tasks;
    }
    return done;
}

/* Stop what is still running: the job failed. rknpu_soft_reset(). */
static void cores_abort(struct rknpu_run *run)
{
    for (unsigned i = 0; i < ncores; i++) {
        if (!cores[i].busy)
            continue;
        run->core[i].int_status = rd(&cores[i], INT_STATUS);
        run->core[i].task_counter = rd(&cores[i], PC_TASK_STATUS) & RKNPU_RUN_MAX_TASKS;
        wr(&cores[i], INT_MASK, 0x0);
        wr(&cores[i], INT_CLEAR, INT_CLEAR_ALL);
        cores[i].busy = 0;
    }
    for (unsigned i = 0; i < ncores; i++)
        core_reset(i);
}

/* One job: start each core that has a chain, return when all have ended.
 * (Linux queues jobs per core and lets a submit wait or not; here a submit
 * waits, and programs take turns: one devctl at a time.) */
static void run_job(struct rknpu_run *run)
{
    static char text[200];
    const char *error = 0;
    unsigned running = 0;
    uint64_t t0 = clock_us(), limit = (uint64_t)(run->timeout_ms ? run->timeout_ms : DEFAULT_TIMEOUT_MS) * 1000;

    for (unsigned i = 0; i < RKNPU_RUN_CORES && !error; i++) {
        if (!run->core[i].tasks)
            continue;
        if (i >= ncores)
            error = "the job is for a core that is not in use";
        else if (run->core[i].tasks > RKNPU_RUN_MAX_TASKS)
            error = "more than 4095 tasks in one chain";
        else if (!run->core[i].int_mask)
            error = "a chain whose last task asks for no interrupt";
    }
    for (unsigned i = 0; i < ncores && !error; i++)
        if (run->core[i].tasks) {
            core_start(i, run);
            running++;
        }
    while (running && !error) {
        uint64_t spent = clock_us() - t0;
        int timed_out = spent > limit, r = -1;
        if (!options.poll && !timed_out) {
            /* Wait for a core's interrupt: a pulse whose value is the core. */
            struct _pulse pulse;
            struct sigevent unblock;
            uint64_t ns = (limit - spent + 1000) * 1000;
            SIGEV_UNBLOCK_INIT(&unblock);
            TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, &unblock, &ns, 0);
            r = MsgReceive(irq_chid, &pulse, sizeof(pulse), 0);
            if (r == 0 && pulse.code == PULSE_NPU && (unsigned)pulse.value.sival_int < ncores) {
                unsigned i = (unsigned)pulse.value.sival_int;
                if (cores[i].busy) {
                    if (core_service(i, run, &error))
                        running--;
                } else {
                    wr(&cores[i], INT_CLEAR, INT_CLEAR_ALL);
                }
                InterruptUnmask(descs[i].irq, cores[i].irq_id);
                continue;
            }
        }
        /* polling, or no interrupt in all that time: look at each core */
        for (unsigned i = 0; i < ncores && !error; i++)
            if (cores[i].busy && core_service(i, run, &error))
                running--;
        if (running && !error && timed_out) {
            unsigned n = (unsigned)snprintf(text, sizeof(text), "no end after %u ms:", (unsigned)(limit / 1000));
            for (unsigned i = 0; i < ncores && n < sizeof(text); i++)
                if (cores[i].busy)
                    n += (unsigned)snprintf(text + n, sizeof(text) - n, " core %u at task %u of %u (status %x, raw %x, wants %x)",
                                            i, rd(&cores[i], PC_TASK_STATUS) & RKNPU_RUN_MAX_TASKS, run->core[i].tasks,
                                            rd(&cores[i], INT_STATUS), rd(&cores[i], INT_RAW_STATUS), run->core[i].int_mask);
            error = text;
        }
    }
    if (error)
        cores_abort(run);
    run->hw_us = clock_us() - t0;
    run->failed = error != 0;
    snprintf(run->error, sizeof(run->error), "%s", error ? error : "");
    jobs_run++;
    jobs_failed += error != 0;
}

/* ---- /dev/rknpu ---- */

/* What programs have mapped: taken away again when they close the device. */
#define NBUFFERS 1024
static struct { int pid, coid; uint32_t address, size; } buffers[NBUFFERS];

static unsigned status_text(char *out, size_t size)
{
    unsigned n = 0, mapped = 0;
    uint64_t bytes = 0;
    for (unsigned i = 0; i < NBUFFERS; i++)
        if (buffers[i].size)
            mapped++, bytes += buffers[i].size;
    n += (unsigned)snprintf(out + n, size - n, "Rockchip NPU for RKNN, version %u: %u core%s, %s, %s\n", stats.version,
                            ncores, ncores == 1 ? "" : "s", options.no_iommu ? "IOMMUs off (physical addresses)" :
                            "IOMMUs on", options.poll ? "polling" : "interrupts");
    for (unsigned i = 0; i < NDOMAINS; i++)
        n += (unsigned)snprintf(out + n, size - n, "domain %-6s %s\n", domains[i].name, is_on(&domains[i]) ? "on" : "off");
    for (unsigned i = 0; i < NCORES; i++) {
        if (cores[i].on)
            n += (unsigned)snprintf(out + n, size - n, "core %u  npu@%lx  interrupt %d  %lu tasks\n", i,
                                    (unsigned long)descs[i].pc, descs[i].irq, (unsigned long)stats.core_tasks[i]);
        else
            n += (unsigned)snprintf(out + n, size - n, "core %u  npu@%lx  not in use\n", i, (unsigned long)descs[i].pc);
    }
    n += (unsigned)snprintf(out + n, size - n, "jobs    %lu run, %lu failed; %lu tasks, %lu us in all; %u stopped by the IOMMUs\n",
                            jobs_run, jobs_failed, (unsigned long)stats.tasks_run, (unsigned long)stats.task_us, stats.faults);
    n += (unsigned)snprintf(out + n, size - n, "buffers %u mapped, %lu KiB\n", mapped, (unsigned long)(bytes >> 10));
    return n < size ? n : (unsigned)size - 1;
}

#define NOPEN 16
static struct { int pid, coid; unsigned offset; } opens[NOPEN];

static int open_slot(const struct _msg_info *info, int make)
{
    int spare = -1;
    for (int i = 0; i < NOPEN; i++) {
        if (opens[i].pid == info->pid && opens[i].coid == info->coid)
            return i;
        if (!opens[i].pid && spare < 0)
            spare = i;
    }
    if (make && spare >= 0) {
        opens[spare].pid = info->pid;
        opens[spare].coid = info->coid;
        opens[spare].offset = 0;
    }
    return make ? spare : -1;
}

static int do_map(const struct _msg_info *info, struct rocket_map *m)
{
    int slot = -1;
    for (int i = 0; i < NBUFFERS && slot < 0; i++)
        if (!buffers[i].size)
            slot = i;
    if (slot < 0 || !m->size || (m->phys & 4095))
        return slot < 0 ? ENOMEM : EINVAL;
    if (options.no_iommu) {
        if (m->phys + m->size > 0x100000000ull)
            return ERANGE;              /* out of the NPU's reach without its IOMMU */
        m->address = (uint32_t)m->phys;
    } else if (!(m->address = mmu_map(m->phys, m->size))) {
        return ENOMEM;
    }
    buffers[slot].pid = info->pid, buffers[slot].coid = info->coid;
    buffers[slot].address = m->address, buffers[slot].size = m->size;
    return EOK;
}

/* One buffer of a program, or (address 0) all of them. */
static int do_unmap(const struct _msg_info *info, uint32_t address)
{
    int found = 0;
    for (int i = 0; i < NBUFFERS; i++)
        if (buffers[i].size && buffers[i].pid == info->pid && buffers[i].coid == info->coid &&
            (!address || buffers[i].address == address)) {
            if (!options.no_iommu)
                mmu_unmap(buffers[i].address, buffers[i].size);
            buffers[i].size = 0;
            found = 1;
        }
    return found || !address ? EOK : EINVAL;
}

int main(void)
{
    int mode = (int)__nsk_arg[1];
    options.cores = __nsk_arg[0] >= 1 && __nsk_arg[0] <= (long)NCORES ? (int)__nsk_arg[0] : (int)NCORES;
    options.poll = (mode & 1) != 0;
    options.no_iommu = (mode & 2) != 0;

    /* Somebody has the NPU already: starting here would reset the cores
     * and turn the IOMMUs to another page table under it. */
    int other = open("/dev/rknpu", O_RDONLY);
    if (other >= 0) {
        close(other);
        printf("rknpu: devrknpu is running already\n");
        return 2;
    }
    if ((other = open("/dev/rocket", O_RDONLY)) >= 0) {
        close(other);
        printf("rknpu: devrocket is running and has the NPU: \"slay devrocket\" first\n");
        return 2;
    }
    const char *bad = npu_open();
    if (bad) {
        printf("rknpu: %s\n", bad);
        return 3;
    }
    int chid = ChannelCreate(0);
    if (chid < 0 || nsk_path_attach("/dev/rknpu", chid) < 0) {
        printf("rknpu: /dev/rknpu is taken\n");
        return 4;
    }
    pthread_setname_np(0, "devrknpu");
    printf("rknpu: Rockchip NPU version %u, %u core%s, %s, %s: /dev/rknpu\n", stats.version, ncores,
           ncores == 1 ? "" : "s", options.no_iommu ? "IOMMUs off" : "IOMMUs on",
           options.poll ? "polling" : "interrupts");

    static union {
        uint16_t        type;
        struct _io_read rd;
        struct { struct _io_devctl dc; union { struct rocket_map map; struct rknpu_run run;
                                               struct rocket_info info; uint8_t raw[IO_DEVCTL_MAX]; } d; } ctl;
        char            raw[sizeof(struct _io_connect) + IO_PATH_MAX];
    } msg;
    static char text[768];

    for (;;) {
        struct _msg_info info;
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), &info);
        int slot;

        if (rcvid < 0)
            return 5;
        if (rcvid == 0) {                               /* a client ended without closing */
            const struct _pulse *pulse = (const struct _pulse *)&msg;
            for (int i = 0; pulse->code == _PULSE_CODE_DISCONNECT && i < NOPEN; i++)
                if (opens[i].pid && opens[i].coid == pulse->value.sival_int) {
                    struct _msg_info gone = { 0 };
                    gone.pid = opens[i].pid;
                    gone.coid = opens[i].coid;
                    do_unmap(&gone, 0);
                    memset(&opens[i], 0, sizeof(opens[i]));
                }
            continue;
        }
        if (msg.type == _IO_CONNECT) {
            MsgReply(rcvid, open_slot(&info, 1) >= 0 ? 0 : -EBUSY, 0, 0);
        } else if (msg.type == _IO_CLOSE) {
            do_unmap(&info, 0);                         /* what it left mapped */
            if ((slot = open_slot(&info, 0)) >= 0)
                memset(&opens[slot], 0, sizeof(opens[slot]));
            MsgReply(rcvid, 0, 0, 0);
        } else if (msg.type == _IO_READ) {
            unsigned len = status_text(text, sizeof(text));
            slot = open_slot(&info, 0);
            unsigned at = slot >= 0 ? opens[slot].offset : 0, n = at < len ? len - at : 0;
            if (n > msg.rd.nbytes)
                n = msg.rd.nbytes;
            if (slot >= 0)
                opens[slot].offset = at + n;
            MsgReply(rcvid, n, text + at, n);
        } else if (msg.type == _IO_DEVCTL) {
            unsigned got = info.msglen > (int)sizeof(msg.ctl.dc) ? (unsigned)info.msglen - sizeof(msg.ctl.dc) : 0;
            unsigned out = 0;
            int e = EOK, dcmd = msg.ctl.dc.dcmd;
            if (dcmd == DCMD_ROCKET_MAP && got >= sizeof(struct rocket_map)) {
                e = do_map(&info, &msg.ctl.d.map);
                out = sizeof(struct rocket_map);
            } else if (dcmd == DCMD_ROCKET_UNMAP && got >= sizeof(struct rocket_map)) {
                e = msg.ctl.d.map.address ? do_unmap(&info, msg.ctl.d.map.address) : EINVAL;
            } else if (dcmd == DCMD_RKNPU_RUN && got >= sizeof(struct rknpu_run)) {
                run_job(&msg.ctl.d.run);
                out = sizeof(struct rknpu_run);
            } else if (dcmd == DCMD_ROCKET_INFO) {
                stats.buffers = 0;
                for (unsigned i = 0; i < NBUFFERS; i++)
                    stats.buffers += buffers[i].size != 0;
                msg.ctl.d.info = stats;
                out = sizeof(struct rocket_info);
            } else {
                e = ENOSYS;
            }
            if (e) {
                MsgError(rcvid, e);
            } else {
                struct _io_devctl_reply *rep = (void *)&msg.ctl.dc;
                *rep = (struct _io_devctl_reply){ 0, 0, out, 0 };
                MsgReply(rcvid, 0, &msg, sizeof(*rep) + out);
            }
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }
}
