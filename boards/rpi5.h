/* Raspberry Pi 5 (BCM2712): -M raspi5b. Same addresses as the QNX BSP's
 * startup (init_intrinfo.c, main.c). */
#define BOARD_NAME        "raspberrypi5"
#define UART_PL011_BASE   0x107D001000UL /* UART10, debug header */
#define UART_IRQ          153            /* SPI 121 */
#define UART_CLK_HZ       44236800U      /* from BSP: "0x107d001000^2.115200.44236800" */
#define GICD_BASE         0x107FFF9000UL /* GIC-400 */
#define GICC_BASE         0x107FFFA000UL
#define TIMER_IRQ         30
#define TEXT_OFFSET       0x0
#define RAM_BASE          0x0UL
#define GEM_BASE          0x1F00100000UL /* Ethernet MAC in RP1; needs pciex4_reset=0 */
#define RAM_SIZE          0x40000000UL  /* the first GiB is mapped */
#define POOL_END          0x38000000UL  /* 896 MiB of it for processes */
