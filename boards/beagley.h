/* BeagleBoard.org BeagleY-AI (Texas Instruments AM67A, "J722S": four
 * Cortex-A53), booted by U-Boot with booti, at EL2, with TF-A (BL31)
 * providing PSCI. Addresses from the QNX BSP for the J722S EVM
 * (images/j722s-evm.build: devc-seromap 0x02800000,210 and startup's -r
 * reserved ranges) and Linux's k3-j722s device trees.
 *
 * Only the basic peripherals are used at boot: the console UART, the GIC,
 * the timers and the four CPUs. What else the board has is listed, commented
 * out, in boards/beagley.init.sh. */
#define BOARD_NAME        "beagley-ai"
#define UART_DW_BASE      0x02800000UL  /* main_uart0, the debug header, 115200 from U-Boot: a 16550
                                           with registers 4 bytes apart, as the DesignWare one */
#define UART_IRQ          210           /* SPI 178 */
#define GICD_BASE         0x01800000UL  /* GICv3 */
#define GICR_BASE         0x01880000UL
#define GICR_SIZE         0x00080000UL  /* four CPUs, 0x20000 apart */
#define TIMER_IRQ         30
/* U-Boot's kernel_addr_r is 0x82000000: RAM starts at 0x80000000, and the
 * image header's text offset says where in it the kernel is linked. QEMU's
 * beagley-ai machine loads it by the same rule. */
#define TEXT_OFFSET       0x2000000
#define IMAGE_FLAGS       0xa           /* little endian, 4K pages, anywhere in RAM */
#define RAM_BASE          0x80000000UL
#define RAM_SIZE          0x80000000UL  /* the RAM below 4 GiB is mapped (the device tree is
                                           somewhere in it); the board has 4 GiB in all */
#define POOL_END          0x99000000UL  /* from 0x99a00000 the memory is the other cores' (R5F,
                                           C7x) and, at 0x9e780000, TF-A's and OP-TEE's:
                                           QNX's startup reserves 0x99a00000 to 0xc0000000 */
/* Linux's device tree reserves 0xa0000000 to 0xa6c00000 for the R5F and C7x
 * processors: for each a megabyte shared with the main processor, then 15
 * for its firmware. A privileged process may map it (devthames does, to
 * load and talk to the C7x cores). */
#define SHARED_MEM_BASE   0xa0000000UL
#define SHARED_MEM_END    0xa6c00000UL
