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

    page_init(V2P(__image_end), POOL_END);
    if (dtb)
        page_reserve(dtb_pa, dtb_pa + be32(dtb + 4));   /* keep clear of the device tree */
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
