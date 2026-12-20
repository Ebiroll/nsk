/* io-net with the Wi-Fi driver: NET_BASE in boards/esp32s31.h. Small parts
 * go to the on-chip memory below the kernel, which the radio's DMA and the
 * driver's interrupt code want; the rest of it is a heap (os.c). */
ENTRY(_start)
PHDRS {
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
    sram PT_LOAD FLAGS(6);
    tls PT_TLS FLAGS(4);
}
SECTIONS {
    . = 0x50100000;
    .text : { *(.text .text.* .iram1 .iram1.* .wifi*iram .wifi*iram.* .phyiram .phyiram.* .coex*iram .coex*iram.*) } :text
    .rodata : {
        *(.rodata .rodata.* .srodata .srodata.* .rodata_wlog_error .rodata_wlog_error.*
          .rodata_wlog_warning .rodata_wlog_warning.* .rodata_wlog_info .rodata_wlog_info.*
          .rodata_wlog_debug .rodata_wlog_debug.* .rodata_wlog_verbose .rodata_wlog_verbose.*)
    } :text
    . = ALIGN(64);
    .preinit_array : { __preinit_array_start = .; KEEP(*(.preinit_array)) __preinit_array_end = .; } :data
    .init_array : {
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array))
        __init_array_end = .;
    } :data
    .fini_array : {
        __fini_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*)))
        KEEP(*(.fini_array))
        __fini_array_end = .;
    } :data
    .tdata : { *(.tdata .tdata.*) } :data :tls
    .tbss : { *(.tbss .tbss.*) } :data :tls
    .sram 0x2f000000 : AT(0x2f000000) {
        *libpp.a:(.data .data.* .sdata .sdata.*)
        *libcore.a:(.data .data.* .sdata .sdata.* .bss .bss.* .sbss .sbss.* COMMON)
        *libnet80211.a:(.data .data.* .sdata .sdata.*)
        *libphy.a:(.data .data.* .sdata .sdata.* .bss .bss.* .sbss .sbss.* COMMON)
        *libcoexist.a:(.data .data.* .sdata .sdata.* .bss .bss.* .sbss .sbss.* COMMON)
        *(.dram1 .dram1.*)
        . = ALIGN(16);
        __sram_heap_start = .;
    } :sram
    __sram_heap_end = 0x2f010000;
    /* and above the kernel, up to what the ROM keeps */
    __sram_heap2_start = 0x2f070000;
    __sram_heap2_end = 0x2f07e000;
    . = ADDR(.tbss) + SIZEOF(.tbss);
    . = ALIGN(16);
    .data : { *(.data .data.* .sdata .sdata.*) } :data
    .bss : { *(.bss .bss.* .sbss .sbss.* COMMON) } :data
    _end = .;
    ASSERT(_end <= 0x502f0000, "io-net is too large for its place: NET_SIZE")
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.riscv.attributes) }
}
