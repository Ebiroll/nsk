/* Radxa ROCK 5B (Rockchip RK3588), booted by U-Boot with booti, at EL2,
 * with TF-A (BL31) providing PSCI. Addresses from the RK3588 TRM and
 * Linux's rk3588-base.dtsi. */
#define BOARD_NAME        "radxa-rock5b"
#define UART_DW_BASE      0xFEB50000UL  /* UART2, the debug header, 1.5 Mbit/s from U-Boot */
#define SDMMC_BASE        0xFE2C0000UL  /* the SD card slot (dw_mmc): see user/fs/dwmmc.c */
#define RTL_BASE          0xA00100000UL /* the RTL8125's registers (BAR2 as U-Boot sets it: PCI 0x40100000 in
                                           pcie@fe190000's 64-bit window at 0xa_0000_0000), see user/net/rtl8125.c */
#define UART_IRQ          365           /* SPI 333 */
#define GICD_BASE         0xFE600000UL  /* GIC-600: a GICv3 */
#define GICR_BASE         0xFE680000UL
#define GICR_SIZE         0x00100000UL  /* eight CPUs, 0x20000 apart */
#define TIMER_IRQ         30
/* U-Boot's kernel_addr_r. The image header asks booti to leave it where it
 * is loaded (IMAGE_FLAGS bit 3) rather than move it to the start of RAM,
 * where TF-A lives; the kernel only runs at the address it is linked for. */
#define TEXT_OFFSET       0x0
#define IMAGE_FLAGS       0xa           /* little endian, 4K pages, anywhere in RAM */
#define NO_MAP_BELOW_TEXT 1             /* TF-A's memory: not mapped at all, not even read-only */
#define RAM_BASE          0x0UL
#define RAM_SIZE          0xF0000000UL  /* RAM below the peripheral window (0xf0000000 and up) is mapped:
                                           U-Boot puts the device tree near the top of the first 4 GiB
                                           (about 0xecb83000) unless fdt_high says otherwise */
#define POOL_END          0x08400000UL  /* below where OP-TEE goes (0x08400000) if the boot
                                           loader has one, and U-Boot's fdt_addr_r (0x0a100000) */
/* With U-Boot's device tree the pool is larger: to the end of the RAM the
 * tree tells of, as far as the kernel maps it, less the tree itself, what
 * the tree reserves, and where OP-TEE would be (the tree need not say). */
#define POOL_MAX          (RAM_BASE + RAM_SIZE)
#define POOL_KEEP_START   0x08400000UL
#define POOL_KEEP_END     0x0a200000UL
