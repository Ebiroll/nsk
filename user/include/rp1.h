/* RP1's interrupts on the Raspberry Pi 5: see user/lib/rp1.c. In the C library, for io-net and devusb. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#define RP1_IRQ_ETH  6
#define RP1_IRQ_USB0 31         /* the xHCI controller at RP1 + 0x200000 */
#define RP1_IRQ_USB1 36         /* and the one at RP1 + 0x300000 */
int  rp1_irq_enable(unsigned line);     /* the GIC interrupt number, or negative */
void rp1_irq_ack(unsigned line);
#ifdef __cplusplus
}
#endif
