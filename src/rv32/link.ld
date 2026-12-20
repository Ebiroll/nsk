ENTRY(_start)
MEMORY { SRAM (rwx) : ORIGIN = 0x2f010000, LENGTH = 384K }
/* Keep writable data out of the executable ELF segment with both linkers. */
PHDRS {
    code PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
    tls PT_TLS FLAGS(4);
}
SECTIONS {
    .text : { KEEP(*(.entry)) *(.text*) } > SRAM :code
    .rodata : { *(.rodata* .srodata*) } > SRAM :code
    .data : { *(.data* .sdata*) } > SRAM :data
    .tdata : { __tdata_start = .; *(.tdata*) __tdata_end = .; } > SRAM :data :tls
    .tbss : { *(.tbss*) __tbss_end = .; } > SRAM :data :tls
    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.bss* .sbss* COMMON)
        . = ALIGN(16);
        __bss_end = .;
        . += 16K;
        __trap_top = .;
        . += 16K;
        __trap_top1 = .;
        __heap_start = .;
    } > SRAM :data
    __heap_end = ORIGIN(SRAM) + LENGTH(SRAM);
    ASSERT(__heap_end - __heap_start >= 64K, "insufficient kernel heap")
}
