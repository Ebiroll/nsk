/* CPU discovery and release. Only the boot CPU parses the flattened tree. */
#include "kernel.h"

struct cpu cpus[MAX_CPUS];
unsigned online_cpus = 1;
static unsigned arrived[MAX_CPUS];
extern char secondary_entry[];

enum method { NONE, SPIN, PSCI };
enum conduit { NO_PSCI, PSCI_SMC, PSCI_HVC };

struct boot_cpu {
    uint64_t mpidr, release;
    enum method method;
    int disabled;
};
static struct boot_cpu discovered[MAX_CPUS];
static enum conduit psci_conduit;

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int string_is(const uint8_t *p, size_t n, const char *s)
{
    size_t len = strlen(s) + 1;
    return len == n && !memcmp(p, s, len);
}

static void cpu_property(struct boot_cpu *cpu, const char *name, const uint8_t *p, size_t n)
{
    if (!strcmp(name, "reg") && (n == 4 || n == 8))
        cpu->mpidr = n == 4 ? be32(p) : ((uint64_t)be32(p) << 32 | be32(p + 4));
    else if (!strcmp(name, "cpu-release-addr") && n == 8)
        cpu->release = (uint64_t)be32(p) << 32 | be32(p + 4);
    else if (!strcmp(name, "enable-method")) {
        if (string_is(p, n, "spin-table")) cpu->method = SPIN;
        if (string_is(p, n, "psci")) cpu->method = PSCI;
    } else if (!strcmp(name, "status"))
        cpu->disabled = !string_is(p, n, "okay") && !string_is(p, n, "ok");
}

/* Read CPU nodes beneath /cpus and the top-level PSCI method. */
static int discover(const uint8_t *dt)
{
    if (!dt || be32(dt) != 0xd00dfeed)
        return 0;
    uint32_t total = be32(dt + 4);
    if (total < 40)
        return 0;
    uint32_t off = be32(dt + 8), strings = be32(dt + 12);
    uint32_t strsize = be32(dt + 32), size = be32(dt + 36);
    uint64_t boot_mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(boot_mpidr));
    boot_mpidr &= 0xff00ffffffUL;
    if (total > 2 * 1024 * 1024 || off > total || strings > total ||
        size > total - off || strsize > total - strings)
        return 0;
    const uint8_t *p = dt + off, *end = p + size;
    int depth = 0, cpus_node = 0, cpu_node = 0, psci_node = 0, count = 0;
    struct boot_cpu node = {0};
    while (end - p >= 4) {
        uint32_t token = be32(p);
        p += 4;
        if (token == 1) {                /* FDT_BEGIN_NODE */
            size_t n = 0;
            while (n < (size_t)(end - p) && p[n]) n++;
            size_t skip = (n + 4) & ~(size_t)3;
            if (skip > (size_t)(end - p)) break;
            depth++;
            if (depth == 2) {
                cpus_node = string_is(p, n + 1, "cpus");
                psci_node = string_is(p, n + 1, "psci") || (n > 5 && !memcmp(p, "psci@", 5));
            }
            if (depth == 3 && cpus_node && n > 4 && !memcmp(p, "cpu@", 4)) {
                cpu_node = 1;
                node = (struct boot_cpu){ .mpidr = ~0UL };
            }
            p += skip;
        } else if (token == 2) {         /* FDT_END_NODE */
            if (depth == 3 && cpu_node) {
                if (node.mpidr != ~0UL && node.mpidr != boot_mpidr && !node.disabled && count < MAX_CPUS - 1)
                    discovered[++count] = node;
                cpu_node = 0;
            }
            if (depth == 2) cpus_node = psci_node = 0;
            depth--;
        } else if (token == 3) {         /* FDT_PROP */
            if (end - p < 8) break;
            uint32_t len = be32(p), name = be32(p + 4);
            p += 8;
            size_t skip = ((size_t)len + 3) & ~(size_t)3;
            if (skip > (size_t)(end - p) || name >= strsize) break;
            const char *key = (const char *)dt + strings + name;
            if ((cpu_node && depth == 3) || (psci_node && depth == 2)) {
                size_t k = 0, available = strsize - name;
                while (k < available && key[k]) k++;
                if (k == available) break;
                if (cpu_node)
                    cpu_property(&node, key, p, len);
                else if (!strcmp(key, "method")) {
                    if (string_is(p, len, "smc")) psci_conduit = PSCI_SMC;
                    if (string_is(p, len, "hvc")) psci_conduit = PSCI_HVC;
                }
            }
            p += skip;
        } else if (token != 4) {         /* FDT_NOP */
            break;
        }
    }
    return count;
}

#ifndef SPIN_TABLE
/* SMCCC v1.0 lets the callee clobber x4-x17 */
#define CPU_ON_CLOBBERS "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", \
                        "x12", "x13", "x14", "x15", "x16", "x17"

static long cpu_on(uint64_t mpidr, unsigned id)
{
    register uint64_t x0 __asm__("x0") = 0xc4000003;     /* PSCI CPU_ON (64) */
    register uint64_t x1 __asm__("x1") = mpidr;
    register uint64_t x2 __asm__("x2") = V2P(secondary_entry);
    register uint64_t x3 __asm__("x3") = id;
    if (psci_conduit == PSCI_SMC)
        __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: CPU_ON_CLOBBERS);
    else
        __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: CPU_ON_CLOBBERS);
    return (int32_t)x0;
}
#endif

long psci_power(int off)
{
#ifdef SPIN_TABLE
    (void)off;
    return -ENOSYS;
#else
    register uint64_t x0 __asm__("x0") = off ? 0x84000008 : 0x84000009;   /* SYSTEM_OFF, SYSTEM_RESET */
    if (psci_conduit == PSCI_SMC)
        __asm__ volatile("smc #0" : "+r"(x0) :: CPU_ON_CLOBBERS);
    else if (psci_conduit == PSCI_HVC)
        __asm__ volatile("hvc #0" : "+r"(x0) :: CPU_ON_CLOBBERS);
    return -ENOSYS;
#endif
}

void smp_start(const void *dtb, int firmware_el)
{
    int count = discover(dtb);
#ifdef SPIN_TABLE
    (void)firmware_el;
    if (!dtb) {                         /* Pi armstub boot without a device tree */
        count = MAX_CPUS - 1;
        for (int i = 1; i <= count; i++)
            discovered[i] = (struct boot_cpu){ i, SPIN_TABLE + 8u * i, SPIN, 0 };
    }
#endif
    for (int i = 1; i <= count; i++) {
        struct boot_cpu *c = &discovered[i];
        unsigned id = i;
#ifdef SPIN_TABLE
        if (c->method != SPIN || c->mpidr >= MAX_CPUS || !c->release ||
            c->release < RAM_BASE || c->release >= RAM_BASE + RAM_SIZE || (c->release & 7))
            continue;
        id = c->mpidr;                   /* armstub passes no context ID */
        uint64_t *slot = (uint64_t *)c->release;   /* boot CPU still has its identity map */
        *slot = V2P(secondary_entry);
        __asm__ volatile("dc cvac, %0; dsb sy; sev" :: "r"(slot) : "memory");
#else
        if (firmware_el == 3 || c->method != PSCI || !psci_conduit)
            continue;
        /* PSCI passes this logical index back in x0, irrespective of how
         * the board encodes the physical affinity levels in MPIDR. */
        long rc = cpu_on(c->mpidr, id);
        if (rc) {
            kprintf("smp: CPU %u CPU_ON returned %ld\n", id, rc);
            continue;
        }
#endif
        uint64_t deadline = timer_ns() + 250000000;
        while (!__atomic_load_n(&arrived[id], __ATOMIC_ACQUIRE) && timer_ns() < deadline)
            __asm__ volatile("yield");
        if (__atomic_load_n(&arrived[id], __ATOMIC_ACQUIRE))
            online_cpus |= 1u << id;
        else
            kprintf("smp: CPU %u startup timed out\n", id);
    }
    mmu_drop_identity();
    kprintf("smp     : %d CPUs online, runmask 0x%x\n", __builtin_popcount(online_cpus), online_cpus);
}

/* What each CPU says about itself, for /proc/cpuinfo: the ID registers can
 * only be read on the CPU they describe (and not from EL0). */
struct cpu_ident cpu_idents[MAX_CPUS];

void cpu_ident_note(int cpu)
{
    struct cpu_ident *c = &cpu_idents[cpu];
    __asm__ volatile("mrs %0, midr_el1" : "=r"(c->midr));
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(c->pfr0));
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(c->isar0));
    __asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(c->isar1));
}

void secondary_main(void)
{
    cpu_ident_note(cpu_id());
    mmu_drop_identity();
    __asm__ volatile("msr oslar_el1, xzr; isb");
    gic_cpu_init();
    timer_cpu_init();
    __atomic_store_n(&arrived[cpu_id()], 1, __ATOMIC_RELEASE);
    kernel_lock();                       /* boot CPU publishes idle threads and online mask */
    if (!(online_cpus & (1u << cpu_id()))) {
        kernel_unlock();
        for (;;) __asm__ volatile("wfi");
    }
    kernel_start();
}
