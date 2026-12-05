/* The board header (boards/<BOARD>.h) is force-included by the Makefile. */
#pragma once
#ifndef BOARD_NAME
#error "build with make BOARD=virt|virt3|rpi4|rpi5|rock5b"
#endif

/* The console UART: an ARM PL011, or a DesignWare 8250 (Rockchip). */
#ifdef UART_DW_BASE
#define UART_BASE         UART_DW_BASE
#define DEVC_SER_KIND     (1 << 16)     /* told to devc-ser with the irq: 1 = 8250 */
#else
#define UART_BASE         UART_PL011_BASE
#define DEVC_SER_KIND     0
#endif
