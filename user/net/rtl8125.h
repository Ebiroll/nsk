/* Realtek RTL8125 2.5 Gbit Ethernet on PCIe (ROCK 5B). Same interface as gem.h.
 * The argument of rtl8125_init is the CPU address of the chip's register BAR. */
#pragma once
#include <stddef.h>
#include <stdint.h>

int  rtl8125_init(uint64_t bar, uint8_t mac[6]);
int  rtl8125_link(int *speed);
int  rtl8125_send(const void *frame, size_t len);
size_t rtl8125_recv(void *buf);
uint32_t rtl8125_irq_ack(void);
void rtl8125_tick(void);     /* once a second: restarts a receiver that has gone deaf */
