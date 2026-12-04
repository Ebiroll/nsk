/* RP1's interrupts on the Raspberry Pi 5: see rp1.c. */
#pragma once
#define RP1_IRQ_ETH 6
int  rp1_irq_enable(unsigned line);     /* the GIC interrupt number, or negative */
void rp1_irq_ack(unsigned line);
