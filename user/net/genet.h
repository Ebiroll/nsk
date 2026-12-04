/* Broadcom GENET v5 Ethernet MAC (Raspberry Pi 4). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define GENET_MTU_FRAME 1518

int  genet_init(uint64_t reg_base, uint8_t mac[6]);     /* 0, or a negative errno */
int  genet_link(int *speed);                            /* 1 if the PHY reports a link */
int  genet_send(const void *frame, size_t len);         /* 0, or -EAGAIN if the ring is full */
/* Copies the next received frame into buf (at least GENET_MTU_FRAME bytes)
 * and returns its length; 0 if there is none. */
size_t genet_recv(void *buf);
uint32_t genet_irq_ack(void);                           /* read and clear the interrupt causes */
