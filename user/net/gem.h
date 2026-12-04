/* Cadence GEM Ethernet MAC inside the RP1 chip (Raspberry Pi 5). Same
 * interface as genet.h, so io-net can use either. */
#pragma once
#include <stddef.h>
#include <stdint.h>

int  gem_init(uint64_t reg_base, uint8_t mac[6]);
int  gem_link(int *speed);
int  gem_send(const void *frame, size_t len);
size_t gem_recv(void *buf);
uint32_t gem_irq_ack(void);
int  gem_irq_setup(void);                               /* interrupt number, or 0: poll */
