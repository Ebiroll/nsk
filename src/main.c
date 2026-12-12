/*
 * kmain: the "startup" stage. In QNX, startup-* initialises the board and
 * builds the syspage before procnto runs; here it is one function that
 * brings up the console, GIC and timer and then hands over to the kernel.
 */
#include "kernel.h"

#define FDT_MAGIC 0xd00dfeed

static uint32_t be32(const void *p)
{
    const uint8_t *b = p;
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

#ifdef POOL_MAX
/* What the device tree says about memory: where the RAM the kernel sits in
 * ends (0: not said), and, given to `reserve`, what is not ours in it: the
 * memory reservation block and the nodes under /reserved-memory that have
 * an address. Everything read is checked against the tree's size. */
static uint64_t fdt_cells(const uint8_t *p, int cells)
{
    uint64_t v = 0;
    for (int i = 0; i < cells; i++)
        v = v << 32 | be32(p + 4 * i);
    return v;
}

static uint64_t fdt_memory(const uint8_t *dtb, uint64_t inside, void (*reserve)(uint64_t start, uint64_t end),
                           void (*ram)(uint64_t start, uint64_t end))
{
    const uint32_t total = be32(dtb + 4), structs = be32(dtb + 8), strings = be32(dtb + 12), rsv = be32(dtb + 16);
    uint64_t ram_end = 0;
    for (uint32_t at = rsv; reserve && at >= 40 && at + 16 <= total; at += 16) {
        const uint64_t start = fdt_cells(dtb + at, 2), size = fdt_cells(dtb + at + 8, 2);
        if (!start && !size)
            break;
        reserve(start, start + size);
    }
    int depth = 0, ac = 2, sc = 1, memory = 0, reserved = 0;
    for (uint32_t at = structs; at >= 40 && at + 4 <= total;) {
        const uint32_t token = be32(dtb + at);
        at += 4;
        if (token == 1) {                               /* a node begins: its name */
            const char *name = (const char *)dtb + at;
            uint32_t len = 0;
            while (at + len < total && name[len])
                len++;
            if (at + len >= total)
                break;
            depth++;
            if (depth == 2) {
                memory = len >= 6 && !memcmp(name, "memory", 6) && (!name[6] || name[6] == '@');
                reserved = len == 15 && !memcmp(name, "reserved-memory", 15);
            }
            at = (at + len + 4) & ~3u;
        } else if (token == 2) {                        /* a node ends */
            if (depth-- == 2)
                memory = reserved = 0;
            if (depth <= 0)
                break;
        } else if (token == 3) {                        /* a property */
            if (at + 8 > total)
                break;
            const uint32_t len = be32(dtb + at), name_at = strings + be32(dtb + at + 4);
            const uint8_t *value = dtb + at + 8;
            if (len > total || at + 8 + len > total || name_at >= total)
                break;
            const char *name = (const char *)dtb + name_at;
            const uint32_t room = total - name_at;
            const int is_reg = room > 3 && !memcmp(name, "reg", 4);
            if (depth == 1 && len == 4 && room > 14 && !memcmp(name, "#address-cells", 15))
                ac = (int)be32(value);
            else if (depth == 1 && len == 4 && room > 11 && !memcmp(name, "#size-cells", 12))
                sc = (int)be32(value);
            else if (is_reg && ac >= 1 && ac <= 2 && sc >= 1 && sc <= 2 &&
                     ((depth == 2 && memory) || (depth == 3 && reserved)))
                for (uint32_t i = 0; i + 4 * (uint32_t)(ac + sc) <= len; i += 4 * (uint32_t)(ac + sc)) {
                    const uint64_t start = fdt_cells(value + i, ac), size = fdt_cells(value + i + 4 * ac, sc);
                    if (depth == 3) {
                        if (reserve)
                            reserve(start, start + size);
                    } else {
                        if (inside >= start && inside < start + size)
                            ram_end = start + size;
                        if (ram)
                            ram(start, start + size);
                    }
                }
            at = (at + 8 + len + 3) & ~3u;
        } else if (token != 4) {                        /* not a no-op: the end, or damage */
            break;
        }
    }
    return ram_end;
}
#endif

#ifdef POOL_MAX
/* The banks of RAM above what the kernel maps from the start. */
#define NBANKS 8
static struct { uint64_t start, end; } banks[NBANKS];
static int nbanks;

static void high_bank(uint64_t start, uint64_t end)
{
    const uint64_t mapped = RAM_BASE + RAM_SIZE, most = 1UL << 37;      /* the kernel's half holds 2^39 */
    if (start < mapped)
        start = mapped;
    if (end > most)
        end = most;
    if (start >= end || nbanks == NBANKS)
        return;
    int at = nbanks++;
    for (; at > 0 && banks[at - 1].start > start; at--)        /* kept in order */
        banks[at] = banks[at - 1];
    banks[at].start = start;
    banks[at].end = end;
}
#endif

static int current_el(void)
{
    uint64_t el;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
    return (int)(el >> 2);
}

void kmain(uint64_t dtb_pa, int firmware_el)
{
    /* boot.S has already run mmu_init(); we are at the kernel's link address */
    const uint8_t *dtb = 0;
    if (dtb_pa >= RAM_BASE && dtb_pa <= RAM_BASE + RAM_SIZE - 40) {
        const uint8_t *header = P2V(dtb_pa);
        uint32_t size = be32(header + 4);
        if (be32(header) == FDT_MAGIC && size >= 40 && size <= RAM_BASE + RAM_SIZE - dtb_pa)
            dtb = header;
    }

    extern char __image_start[], __image_end[];

    uint32_t fw_div = uart_init();
    kprintf("\n\nnsk %s -- QNX-style microkernel proof of concept, aarch64\n", NSK_VERSION);
    kprintf("board   : %s\n", BOARD_NAME);
    if (fw_div)
        kprintf("uart    : firmware's baud rate divisor kept, %u + %u/64\n", fw_div >> 6, fw_div & 63);

    uint64_t midr;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    cpu_ident_note(0);
    kprintf("cpu     : MIDR %lx (%s), entered at EL%d, running at EL%d\n", midr,
            ((midr >> 4) & 0xfff) == 0xd0b ? "Cortex-A76" :
            ((midr >> 4) & 0xfff) == 0xd08 ? "Cortex-A72" :
            ((midr >> 4) & 0xfff) == 0xd03 ? "Cortex-A53" :
            ((midr >> 4) & 0xfff) == 0xd05 ? "Cortex-A55" : "?", firmware_el, current_el());
    kprintf("image   : %p - %p (physical %lx)\n", __image_start, __image_end,
            V2P(__image_start));

    if (dtb)
        kprintf("dtb     : physical %lx, %u bytes\n", dtb_pa, be32(dtb + 4));
    else
        kprintf("dtb     : none\n");

    uint64_t pool_end = POOL_END;
#ifdef POOL_MAX
    /* With a device tree: all the RAM it gives, as far as the kernel maps
     * it, less what the tree says the firmware keeps. */
    const uint64_t ram_end = dtb ? fdt_memory(dtb, V2P(__image_start), 0, high_bank) : 0;
    if (ram_end > POOL_END)
        pool_end = ram_end < POOL_MAX ? ram_end : POOL_MAX;
#endif
    page_init(V2P(__image_end), pool_end);
    if (dtb)
        page_reserve(dtb_pa, dtb_pa + be32(dtb + 4));   /* keep clear of the device tree */
#ifdef POOL_MAX
    if (pool_end > POOL_END) {
        if (nbanks) {                           /* RAM above the mapped part: map it, add it */
            for (int i = 0; i < nbanks; i++)
                mmu_map_ram(banks[i].start, banks[i].end - banks[i].start);
            page_init_high(banks[0].start, banks[nbanks - 1].end);
            for (int i = 1; i < nbanks; i++)
                page_reserve(banks[i - 1].end, banks[i].start);
        }
        fdt_memory(dtb, V2P(__image_start), page_reserve, 0);
    }
#ifdef POOL_KEEP_START
    page_reserve(POOL_KEEP_START, POOL_KEEP_END);
#endif
    kprintf("ram     : to %lx in the device tree; pages for processes up to %lx\n", ram_end, pool_end);
    for (int i = 0; i < nbanks && pool_end > POOL_END; i++)
        kprintf("ram     : and %lx to %lx\n", banks[i].start, banks[i].end);
#endif
    kprintf("mmu     : on; kernel at KERNEL_BASE + physical, %d kernel tables, "
            "%lu pages for processes\n", mmu_tables_used(), (uint64_t)page_free_count());

    gic_init();
#ifdef GICR_BASE
    kprintf("gic     : v3, GICD %lx GICR %lx, %d interrupt lines\n",
            (uint64_t)GICD_BASE, (uint64_t)GICR_BASE, gic_num_irqs());
#else
    kprintf("gic     : GICD %lx GICC %lx, %d interrupt lines\n",
            (uint64_t)GICD_BASE, (uint64_t)GICC_BASE, gic_num_irqs());
#endif

    __asm__ volatile("msr oslar_el1, xzr; isb");    /* debug exceptions (single-step) usable */
    timer_init();
    kprintf("timer   : %lu Hz, tick %d Hz, RR slice %d ms\n",
            timer_freq(), TICK_HZ, RR_TICKS * 1000 / TICK_HZ);

    kernel_lock();
    smp_start(dtb, firmware_el);
    kernel_init();
    extern char __tdata_start[], __tbss_end[];
    kprintf("memory  : heap %lu KiB, default stack %d KiB, TLS image %lu bytes\n",
            kheap_size() / 1024, DEFAULT_STACK / 1024, (uint64_t)(__tbss_end - __tdata_start));
    int r = ifs_init();
    if (r)
        kprintf("ifs     : no valid image (%d)\n", r);
    else
        kprintf("ifs     : %lu bytes, mountpoint %s\n", (uint64_t)ifs_size(), ifs_mountpoint());
    kprintf("fp/simd : %s\n", FP_STRICT ? "strict (only NSK_THREAD_FPU threads)"
                                        : "lazy (context created on first use)");
    kthread_create(init_main, 0, 0, 10, SCHED_RR, "init");
    kprintf("starting scheduler\n\n");
    kernel_start();
}
