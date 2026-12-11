/*
 * devrocket: the driver of the NPU of Rockchip's RK3588 (the ROCK 5B):
 * three cores of NVDLA descent. After Linux's drivers/accel/rocket and
 * drivers/iommu/rockchip-iommu.c.
 *
 * It is a server, as NSK's drivers are: it owns the NPU's registers and
 * registers /dev/rocket. A program that wants the NPU opens that and sends
 * devctl()s (user/nn/rocket/rocket_msg.h): give this memory of mine an
 * address for the NPU; run these tasks. user/nn/rocket is such a program's
 * side (net_run --use_npu). "cat /dev/rocket" shows the state.
 *
 * What it does:
 *   1. Power: opens the clock gates, switches on the power domains (the
 *      supply's, then one for each core), takes the cores out of reset.
 *      Linux leaves this to its power-domain, clock and reset drivers.
 *   2. The IOMMUs: each core reaches memory only through one. They share a
 *      page table that holds what programs have mapped and nothing else,
 *      so a wrong address in a task is a reported fault, not a write into
 *      someone's memory. Each buffer is followed by an unmapped page.
 *   3. Tasks: a task is a list of register writes ("regcmd") that the
 *      core's program counter unit reads from memory; starting one is ten
 *      register writes (Linux: rocket_job_hw_submit()). Its end is an
 *      interrupt from the core's data-processing unit.
 *   4. The scheduler: a submit carries groups of tasks (an operation of a
 *      model each). The tasks of a group go to whichever core is free,
 *      unless the group must run in order on one core; the next group
 *      starts when the group before has ended.
 *
 * What differs from Linux:
 *  - All programs share one NPU address space (Linux: one for each open
 *    file), and a submit waits until its tasks have ended: programs take
 *    turns, one submit at a time.
 *  - The tasks of one operation run on all cores at once. Linux orders
 *    them one after the other, because each is a job that writes the same
 *    output buffer.
 *  - Programs take their DMA memory themselves and so need I/O privilege
 *    too; NSK has no way yet to hand memory from one process to another.
 *  - A program that ends without unmapping (a crash) leaves its mappings.
 *
 * The NPU's supply, vdd_npu_s0, comes from an RK8602 regulator on I2C that
 * U-Boot leaves on. NSK has no driver for it: if it is off, the outer
 * domain does not come on, and this says so and stops before touching a
 * register of the NPU.
 *
 *   arg0: cores to use, 1 to 3 (0: all three)
 *   arg1: 1: poll for the end of a task instead of taking interrupts
 *         2: no IOMMUs: programs get physical addresses
 *         3: both
 *         8: look only: print the power and clock state, change nothing
 */
#ifdef __USAGE
%C - Rocket: the driver of the NPU of the RK3588 (ROCK 5B); serves /dev/rocket

runio %C [cores [mode]]
    cores   1 to 3 (default: all three)
    mode    1: polling in place of interrupts; 2: no IOMMUs (physical
            addresses); 3: both; 8: only print the power state

"cat /dev/rocket" shows the cores and what they have run.
net_run --use_npu runs a model through it.
#endif
#include <errno.h>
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
#include "nn/rocket/rocket_msg.h"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "nn/rocket/mesa/rkt_registers.h"
#pragma GCC diagnostic pop

static struct rocket_info stats;

#define JOB_TIMEOUT_US  500000          /* Linux: JOB_TIMEOUT_MS */
#define BO_MAX          (4u << 20)      /* the kernel's limit for one DMA allocation */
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
        printf("rocket: %s: going on with %u core%s\n", bad, ncores, ncores == 1 ? "" : "s");
    return 0;
}

/* ---- running tasks ---- */

/* Linux: rocket_job_hw_submit(). */
static void core_start(unsigned index, const struct rocket_task *task)
{
    struct npu_core *c = &cores[index];
    /* The core's number goes into bit 28 and up (from the vendor's driver;
     * the manual calls the bits reserved). */
    uint32_t extra_bit = 0x10000000u * index;

    wr(c, REG_PC_BASE_ADDRESS, 0x1);
    wr(c, REG_CNA_S_POINTER, CNA_S_POINTER_POINTER_PP_EN(1) | CNA_S_POINTER_EXECUTER_PP_EN(1) |
                             CNA_S_POINTER_POINTER_PP_MODE(1) | extra_bit);
    wr(c, REG_CORE_S_POINTER, CORE_S_POINTER_POINTER_PP_EN(1) | CORE_S_POINTER_EXECUTER_PP_EN(1) |
                              CORE_S_POINTER_POINTER_PP_MODE(1) | extra_bit);
    wr(c, REG_PC_BASE_ADDRESS, task->regcmd);
    wr(c, REG_PC_REGISTER_AMOUNTS, PC_REGISTER_AMOUNTS_PC_DATA_AMOUNT((task->regcmd_count + 1) / 2 - 1));
    wr(c, REG_PC_INTERRUPT_MASK, PC_INTERRUPT_MASK_DPU_0 | PC_INTERRUPT_MASK_DPU_1);
    wr(c, REG_PC_INTERRUPT_CLEAR, PC_INTERRUPT_CLEAR_DPU_0 | PC_INTERRUPT_CLEAR_DPU_1);
    wr(c, REG_PC_TASK_CON, PC_TASK_CON_RESERVED_0(1) | PC_TASK_CON_TASK_COUNT_CLEAR(1) | PC_TASK_CON_TASK_NUMBER(1) |
                           PC_TASK_CON_TASK_PP_EN(1));
    wr(c, REG_PC_TASK_DMA_BASE_ADDR, PC_TASK_DMA_BASE_ADDR_DMA_BASE_ADDR(0x0));
    __asm__ volatile("dsb sy" ::: "memory");
    c->busy = 1;
    c->regcmd = task->regcmd;
    c->started = clock_us();
    wr(c, REG_PC_OPERATION_ENABLE, PC_OPERATION_ENABLE_OP_EN(1));
}

/* Has core `index` ended its task? 0: not yet. 1: yes. -1: yes, badly,
 * and *why says how. What Linux's two interrupt handlers do. */
static int core_service(unsigned index, const char **why)
{
    static char text[140];
    struct npu_core *c = &cores[index];
    uint32_t raw = rd(c, REG_PC_INTERRUPT_RAW_STATUS);
    int done = 0;

    if (!options.no_iommu) {
        for (int k = 0; k < 2 && (k == 0 || mmu_at[index][k]); k++) {
            unsigned m = mmu_at[index][k];
            uint32_t status = rd(c, m + RK_MMU_INT_STATUS);
            if (!status)
                continue;
            uint32_t state = rd(c, m + RK_MMU_STATUS), at = rd(c, m + RK_MMU_PAGE_FAULT_ADDR);
            snprintf(text, sizeof(text), "core %u %s address %08x, which is no buffer of this program (command list %08x)",
                     index, status & 2 ? "got a bus error at" : state & RK_MMU_STATUS_PAGE_FAULT_IS_WRITE ?
                     "wrote to" : "read from", at, c->regcmd);
            wr(c, m + RK_MMU_COMMAND, RK_MMU_CMD_ZAP_CACHE);
            wr(c, m + RK_MMU_COMMAND, RK_MMU_CMD_PAGE_FAULT_DONE);
            wr(c, m + RK_MMU_INT_CLEAR, status);
            stats.faults++;
            *why = text;
            done = -1;
        }
    }
    if (done == 0 && (raw & (PC_INTERRUPT_RAW_STATUS_DMA_READ_ERROR | PC_INTERRUPT_RAW_STATUS_DMA_WRITE_ERROR))) {
        snprintf(text, sizeof(text), "core %u reports a memory %s error (status %08x, command list %08x)", index,
                 raw & PC_INTERRUPT_RAW_STATUS_DMA_READ_ERROR ? "read" : "write", raw, c->regcmd);
        *why = text;
        done = -1;
    }
    if (done == 0 && (raw & (PC_INTERRUPT_RAW_STATUS_DPU_0 | PC_INTERRUPT_RAW_STATUS_DPU_1)))
        done = 1;
    if (done == 0 && c->busy && clock_us() - c->started > JOB_TIMEOUT_US) {
        snprintf(text, sizeof(text), "core %u did not finish a task in %d ms (status %08x, command list %08x)", index,
                 JOB_TIMEOUT_US / 1000, raw, c->regcmd);
        *why = text;
        done = -1;
    }
    if (done && c->busy) {
        wr(c, REG_PC_INTERRUPT_MASK, 0x0);
        wr(c, REG_PC_OPERATION_ENABLE, 0x0);
        wr(c, REG_PC_INTERRUPT_CLEAR, 0x1ffff);
        stats.tasks_run++;
        stats.core_tasks[index]++;
        stats.task_us += clock_us() - c->started;
        c->busy = 0;
        if (done < 0)
            core_reset(index);          /* Linux: rocket_reset() */
    }
    return c->busy ? 0 : done;
}

/* The scheduler: run one group of tasks and return when all have ended.
 * Tasks that are independent go to whichever core is free; the others run
 * in order on core 0. (Linux keeps a queue per core and a kernel thread to
 * feed it, and its submit does not wait. Here a program's submit waits,
 * and programs take turns: one devctl at a time.) */
static const char *run_group(const struct rocket_task *tasks, unsigned count, int in_order, unsigned *ended)
{
    const char *error = 0;
    unsigned next = 0, running = 0, usable = in_order ? 1 : ncores;

    while (next < count || running) {
        for (unsigned i = 0; i < usable && next < count && !error; i++)
            if (!cores[i].busy) {
                core_start(i, &tasks[next++]);
                running++;
            }
        if (!running)
            break;
        if (options.poll) {
            for (unsigned i = 0; i < ncores; i++)
                if (cores[i].busy && core_service(i, &error))
                    running--, *ended += !error;
            continue;
        }
        /* Wait for a core's interrupt: a pulse whose value is the core. */
        struct _pulse pulse;
        struct sigevent unblock;
        uint64_t ns = (uint64_t)JOB_TIMEOUT_US * 1000;
        SIGEV_UNBLOCK_INIT(&unblock);
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, &unblock, &ns, 0);
        int r = MsgReceive(irq_chid, &pulse, sizeof(pulse), 0);
        if (r == 0 && pulse.code == PULSE_NPU && (unsigned)pulse.value.sival_int < ncores) {
            unsigned i = (unsigned)pulse.value.sival_int;
            int was_busy = cores[i].busy;
            if (core_service(i, &error) && was_busy)
                running--, *ended += !error;
            InterruptUnmask(descs[i].irq, cores[i].irq_id);
        } else if (r < 0) {             /* no interrupt in 500 ms: see who is late */
            for (unsigned i = 0; i < ncores; i++)
                if (cores[i].busy && core_service(i, &error))
                    running--, *ended += !error;
        }
    }
    return error;
}


/* ---- /dev/rocket ---- */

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
    n += (unsigned)snprintf(out + n, size - n, "Rockchip NPU, version %u: %u core%s, %s, %s\n", stats.version,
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
    n += (unsigned)snprintf(out + n, size - n, "tasks   %lu run, %lu us in all; %u stopped by the IOMMUs\n",
                            (unsigned long)stats.tasks_run, (unsigned long)stats.task_us, stats.faults);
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

static void do_submit(struct rocket_submit *s)
{
    unsigned count = s->count, ended = 0;
    const char *bad = 0;
    for (unsigned first = 0; first < count && !bad;) {
        unsigned n = 1;
        while (first + n < count && !(s->tasks[first + n].flags & ROCKET_TASK_GROUP))
            n++;
        bad = run_group(&s->tasks[first], n, (s->tasks[first].flags & ROCKET_TASK_IN_ORDER) != 0, &ended);
        first += n;
    }
    s->count = ended;
    s->failed = bad != 0;
    snprintf(s->error, sizeof(s->error), "%s", bad ? bad : "");
}

int main(void)
{
    int mode = (int)__nsk_arg[1];
    options.cores = __nsk_arg[0] >= 1 && __nsk_arg[0] <= (long)NCORES ? (int)__nsk_arg[0] : (int)NCORES;
    options.poll = (mode & 1) != 0;
    options.no_iommu = (mode & 2) != 0;

    if (mode & 8) {
        cru = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, CRU_BASE);
        pmu = mmap_device_memory(0, 0x400, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, PMU_BASE);
        if ((void *)cru == MAP_FAILED || (void *)pmu == MAP_FAILED) {
            printf("rocket: cannot map the registers (start it with runio)\n");
            return 1;
        }
        show_state("now");
        return 0;
    }
    const char *bad = npu_open();
    if (bad) {
        printf("rocket: %s\n", bad);
        return 3;
    }
    int chid = ChannelCreate(0);
    /* /dev/accel/accel0 is where Linux puts its first compute accelerator
     * (this NPU, with the rocket driver): the same server under that name too */
    if (chid < 0 || nsk_path_attach("/dev/rocket", chid) < 0 || nsk_path_attach("/dev/accel/accel0", chid) < 0) {
        printf("rocket: /dev/rocket is taken\n");
        return 4;
    }
    pthread_setname_np(0, "devrocket");
    printf("rocket: Rockchip NPU version %u, %u core%s, %s, %s: /dev/rocket\n", stats.version, ncores,
           ncores == 1 ? "" : "s", options.no_iommu ? "IOMMUs off" : "IOMMUs on",
           options.poll ? "polling" : "interrupts");

    static union {
        uint16_t        type;
        struct _io_read rd;
        struct { struct _io_devctl dc; union { struct rocket_map map; struct rocket_submit submit;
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
            } else if (dcmd == DCMD_ROCKET_SUBMIT && got >= sizeof(struct rocket_submit) &&
                       msg.ctl.d.submit.count <= ROCKET_SUBMIT_MAX &&
                       got >= sizeof(struct rocket_submit) + msg.ctl.d.submit.count * sizeof(struct rocket_task)) {
                do_submit(&msg.ctl.d.submit);
                out = sizeof(struct rocket_submit);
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
