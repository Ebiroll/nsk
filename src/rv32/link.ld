ENTRY(_start)
MEMORY { SRAM (rwx) : ORIGIN = 0x2f010000, LENGTH = 384K }
SECTIONS {
    .text : { KEEP(*(.entry)) *(.text*) } > SRAM
    .rodata : { *(.rodata* .srodata*) } > SRAM
    .data : { *(.data* .sdata*) } > SRAM
    .tdata : { __tdata_start = .; *(.tdata*) __tdata_end = .; } > SRAM
    .tbss : { *(.tbss*) __tbss_end = .; } > SRAM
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
    } > SRAM
    __heap_end = ORIGIN(SRAM) + LENGTH(SRAM);
    ASSERT(__heap_end - __heap_start >= 64K, "insufficient kernel heap")
}
