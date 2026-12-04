/* NSK programs: static, linked at 4 MiB, one page-aligned segment each
 * for code, constants and data. .tdata/.tbss become the PT_TLS segment
 * the kernel copies for every thread. */
ENTRY(_start)
SECTIONS
{
    . = 0x400000;
    .text   : { *(.text .text.*) }
    . = ALIGN(4096);
    .rodata : { *(.rodata .rodata.*) }
    . = ALIGN(4096);
    .tdata  : { *(.tdata .tdata.*) }
    .tbss   : { *(.tbss .tbss.*) }
    .data   : { *(.data .data.*) }
    .bss    : { *(.bss .bss.* COMMON) }
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
