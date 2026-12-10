/* Raspberry Pi 4 (BCM2711), low-peripheral mode: -M raspi4b */
#define BOARD_NAME        "raspberrypi4"
#define UART_PL011_BASE   0xFE201000UL  /* UART0 */
#define UART_IRQ          153           /* SPI 121 */
#define UART_CLK_HZ       48000000U
#define GICD_BASE         0xFF841000UL  /* GIC-400 */
#define GICC_BASE         0xFF842000UL
#define TIMER_IRQ         30
#define TEXT_OFFSET       0x80000
#define SPIN_TABLE        0xd8          /* armstub spin table, cores 0-3 at 0xd8.. */
#define RAM_BASE          0x0UL
#define RAM_SIZE          0x40000000UL  /* the first GiB is mapped */
#define POOL_END          0x38000000UL  /* 896 MiB: below the VideoCore's share at the top */
#define VC_MEM_BASE       POOL_END      /* from here up the first GiB is the VideoCore's: the framebuffer */
#define PERIPH_BASE       0xFE000000UL  /* mailbox, watchdog, GPIO: see user/board.c */
#define EMMC2_BASE        0xFE340000UL  /* SD card controller: see user/fs */
#define GENET_BASE        0xFD580000UL  /* Ethernet MAC */
#define GENET_IRQ         189           /* SPI 157 (158 is the priority-queue interrupt) */
