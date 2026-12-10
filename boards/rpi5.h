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
/* Ethernet MAC in RP1, behind PCIe (needs pciex4_reset=0). Where RP1 appears
 * depends on who set PCIe up: the real firmware (2025/08) maps RP1's BAR1 at
 * 0x1c_0000_0000 (outbound window 0x1c_0000_0000 -> PCI 0x8000_0000); the
 * QEMU fork's pcie2-preinit at 0x1f_0000_0000. init tries both. */
#define GEM_BASE          0x1C00100000UL
#define GEM_BASE_ALT      0x1F00100000UL
/* The SoC's peripherals (device tree soc@107c000000): the board server
 * (user/board.c) finds the mailbox, the watchdog and the random number
 * generator from here; the fan is in RP1. */
#define SOC_BASE          0x107C000000UL
/* The SD card slot: SDIO1, an SDHCI (brcm,bcm2712-sdhci, device tree
 * mmc@1000fff000), clocked from the 200 MHz clk_emmc2. See user/fs/sdhci.c */
#define SDIO1_BASE        0x1000FFF000UL
#define SDIO1_CLOCK       200000000U
#define RAM_SIZE          0x40000000UL  /* the first GiB is mapped */
#define POOL_END          0x38000000UL  /* 896 MiB of it for processes */
#define VC_MEM_BASE       POOL_END      /* from here up the first GiB is the VideoCore's: the framebuffer */
