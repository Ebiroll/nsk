/* ARM PL011 UART, or with UART_DW_BASE a DesignWare 8250 (Rockchip), kernel
 * side: set-up and polled output for kprintf only (what QNX calls the debug
 * callout). Everything else, input included, is the job of the driver
 * process user/devc-ser.c. */
#include "kernel.h"

#ifndef UART_DW_BASE

#define DR      0x00
#define FR      0x18
#define IBRD    0x24
#define FBRD    0x28
#define LCRH    0x2c
#define CR      0x30
#define IFLS    0x34
#define IMSC    0x38
#define ICR     0x44

#define FR_RXFE (1u << 4)
#define FR_TXFF (1u << 5)
#define FR_BUSY (1u << 3)
#define IM_RX   (1u << 4)
#define IM_RT   (1u << 6)

#define REG(o)  (UART_PL011_BASE + (o))
#define BAUD    115200

/* Returns the baud rate divisor in use, times 64. If the firmware has left
 * the UART running, its divisor is kept: it knows the real UART clock. (On a
 * real Pi 4 it is 26 + 3/64, the same as UART_CLK_HZ gives.) */
uint32_t uart_init(void)
{
    /* Wait for anything the firmware is still sending, then reprogram. */
    while (mmio_r32(REG(FR)) & FR_BUSY)
        ;
    uint32_t div = mmio_r32(REG(IBRD)) << 6 | (mmio_r32(REG(FBRD)) & 0x3f);
    int running = (mmio_r32(REG(CR)) & 1) && (div >> 6);
    mmio_w32(REG(CR), 0);
    mmio_w32(REG(ICR), 0x7ff);
    if (!running)
        div = (uint32_t)(((uint64_t)UART_CLK_HZ * 4 + BAUD / 2) / BAUD);    /* 64 * clk / (16 * baud) */
    mmio_w32(REG(IBRD), div >> 6);
    mmio_w32(REG(FBRD), div & 0x3f);
    mmio_w32(REG(LCRH), (3u << 5) | (1u << 4));     /* 8N1, FIFOs on */
    mmio_w32(REG(IFLS), 0);                         /* RX irq at 1/8 full */
    mmio_w32(REG(IMSC), 0);
    mmio_w32(REG(CR), (1u << 0) | (1u << 8) | (1u << 9)); /* UARTEN TXE RXE */
    return running ? div : 0;
}

void uart_putc(char c)
{
    if (c == '\n')
        uart_putc('\r');
    while (mmio_r32(REG(FR)) & FR_TXFF)
        ;
    mmio_w32(REG(DR), (uint32_t)(uint8_t)c);
}

#else /* DesignWare APB UART: a 16550 with 32-bit registers (reg-shift 2) */

#define THR     0x00
#define IER     0x04
#define FCR     0x08
#define LSR     0x14

#define LSR_THRE (1u << 5)          /* room in the transmit FIFO */
#define LSR_TEMT (1u << 6)          /* transmitter idle */

#define REG(o)  (UART_DW_BASE + (o))

/* The boot loader has set the clock, the pins and the baud rate (1.5 Mbit/s
 * on Rockchip boards): only the FIFOs and interrupts are ours. Returns 0:
 * no PL011 divisor to report. */
uint32_t uart_init(void)
{
    for (int i = 0; i < 1000000 && !(mmio_r32(REG(LSR)) & LSR_TEMT); i++)
        ;                                           /* U-Boot's last characters */
    mmio_w32(REG(IER), 0);
    mmio_w32(REG(FCR), 0x7);                        /* FIFOs on and emptied, RX irq at 1 byte */
    return 0;
}

void uart_putc(char c)
{
    if (c == '\n')
        uart_putc('\r');
    while (!(mmio_r32(REG(LSR)) & LSR_THRE))
        ;
    mmio_w32(REG(THR), (uint32_t)(uint8_t)c);
}

#endif
