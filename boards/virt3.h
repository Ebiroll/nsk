/* QEMU "virt" machine with a GICv3: -M virt,gic-version=3 -cpu cortex-a72
 * (add virtualization=on to be entered at EL2, as on boards with U-Boot).
 * Everything else as boards/virt.h. */
#include "virt.h"
#undef  BOARD_NAME
#define BOARD_NAME        "qemu-virt-gicv3"
#undef  GICC_BASE
#define GICR_BASE         0x080A0000UL  /* redistributors, 0x20000 apart */
#define GICR_SIZE         0x00080000UL  /* four CPUs */
