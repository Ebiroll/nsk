/* LOAD_ADDR (physical, per board) and KERNEL_BASE come from the Makefile.
 * The kernel is linked at KERNEL_BASE + physical address (upper half,
 * TTBR1) and loaded at the physical address. Section boundaries are page
 * aligned so the MMU can give each its own permissions. */
ENTRY(_start_phys)

SECTIONS
{
    . = KERNEL_BASE + LOAD_ADDR;
    __image_start = .;
    _start_phys = _start - KERNEL_BASE;

    .text : AT(ADDR(.text) - KERNEL_BASE) {
        KEEP(*(.text.boot))
        *(.text .text.*)
    }
    . = ALIGN(4096);
    __text_end = .;

    .rodata : AT(ADDR(.rodata) - KERNEL_BASE) { *(.rodata .rodata.*) }
    . = ALIGN(4096);
    __rodata_end = .;

    .data : AT(ADDR(.data) - KERNEL_BASE) { *(.data .data.*) }

    /* Initial image of the __thread variables; copied to each thread's
     * stack top by kthread_create. Alignment is fixed at 16 so the
     * variables start 16 bytes above TPIDR_EL0 (aarch64 local-exec). */
    .tdata : AT(ADDR(.tdata) - KERNEL_BASE) ALIGN(16) {
        __tdata_start = .;
        *(.tdata .tdata.*)
        __tdata_end = .;
    }
    .tbss : ALIGN(16) {
        __tbss_start = .;
        *(.tbss .tbss.*)
        __tbss_end = .;
    }

    . = ALIGN(16);
    .bss (NOLOAD) : AT(ADDR(.bss) - KERNEL_BASE) {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }

    . = ALIGN(16);
    . += 0x4000;            /* 16 KiB: boot stack, then the kernel stack */
    __stack_top = .;

    . = ALIGN(4096);
    __heap_start = .;       /* kernel thread stacks and FP contexts (kmalloc.c) */
    . += 0x400000;
    __heap_end = .;
    __image_end = .;
    __image_size = __image_end - __image_start;

    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
