/* QEMU "virt" machine: -M virt,gic-version=2 -cpu cortex-a72 */
#define BOARD_NAME        "qemu-virt"
#define UART_PL011_BASE   0x09000000UL
#define UART_IRQ          33            /* SPI 1 */
#define UART_CLK_HZ       24000000U
#define GICD_BASE         0x08000000UL
#define GICC_BASE         0x08010000UL
#define TIMER_IRQ         30            /* EL1 physical timer, PPI 14 */
#define TEXT_OFFSET       0x80000           /* RAM at 0x40000000 */
#define RAM_BASE          0x40000000UL
#define RAM_SIZE          0x40000000UL  /* the first GiB is mapped */
#define POOL_END          (RAM_BASE + 0x1c000000UL)   /* 448 MiB: run.sh gives the machine 512 */
#define POOL_MAX          (RAM_BASE + RAM_SIZE)       /* with a device tree: the RAM it tells of, as far as mapped */
