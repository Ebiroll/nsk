# Radxa ROCK 5B (RK3588)

`make BOARD=rock5b` builds `build/rock5b/nsk.bin`, an arm64 `Image` that U-Boot starts with `booti`.

**State:** builds; not yet run on a board. The parts that are new for this board are tested under QEMU where QEMU can emulate them. The GICv3 code runs as `BOARD=virt3`, which passes the self tests at EL1 and at EL2. The UART, the addresses and the boot flow are not tested.

## What is different from the Raspberry Pis

| | Pi 4 / Pi 5 | ROCK 5B |
|---|---|---|
| Interrupt controller | GIC-400 (GICv2) | GIC-600 (GICv3): `GICR_BASE` in the board header selects the GICv3 code in `src/gic.c` |
| Console | PL011 | DesignWare 8250 (UART2 at 0xFEB50000, SPI 333 = interrupt 365): `UART_DW_BASE` selects it in `src/uart.c`, and init tells `devc-ser` with bit 16 of its irq argument |
| Baud rate | 115200 | 1 500 000, as U-Boot leaves it (NSK does not touch the divisor) |
| Started by | Pi firmware | U-Boot `booti`, at EL2, with TF-A providing PSCI (`smc`) |
| Load address | RAM base + `TEXT_OFFSET` | 0x400000 (U-Boot's `kernel_addr_r`). The image header has flag bit 3 set, so `booti` leaves the image where it was loaded instead of moving it to the start of RAM, where TF-A is |
| CPUs | 4 | 4 of 8: the boot CPU and the next three in the device tree (the Cortex-A55s). `MAX_CPUS` is 4 |
| Memory for processes | 896 MiB | about 120 MiB: from the end of the image to 0x08400000, below where OP-TEE goes if the boot loader includes it |

Memory below the kernel (0 to 0x400000, where TF-A lives) is not mapped at all (`NO_MAP_BELOW_TEXT`), so that no access, not even a speculative one, reaches secure memory.

No drivers for Ethernet, SD/eMMC or the LEDs yet: the network is loopback only, and there is no `/sd`.

## Booting

You need U-Boot on the board (SPI flash or the card), mainline or Radxa's. Connect a 3.3 V USB serial adapter to the debug UART pins of the 40-pin header (pin 6 GND, pin 8 TX, pin 10 RX) and open it at **1500000** baud, e.g. `picocom -b 1500000 /dev/ttyUSB0`.

Copy `build/rock5b/nsk.bin` and the board's device tree (`rk3588-rock-5b.dtb`, from Linux or from Radxa's image) to a FAT or ext4 partition. At the U-Boot prompt (for an SD card, `mmc 1:1`):

```
setenv fdt_high 0xffffffffffffffff
load mmc 1:1 ${kernel_addr_r} nsk.bin
load mmc 1:1 ${fdt_addr_r} rk3588-rock-5b.dtb
booti ${kernel_addr_r} - ${fdt_addr_r}
```

- `kernel_addr_r` must be 0x400000, the address NSK is linked for. Check with `printenv kernel_addr_r`.
- `fdt_high` stops U-Boot from moving the device tree to the top of RAM. NSK reads it only within its first GiB. Without a device tree NSK still boots, but on one CPU.

Or with an `extlinux/extlinux.conf` on the boot partition:

```
label nsk
    kernel /nsk.bin
    fdt /rk3588-rock-5b.dtb
```

## What to look for on the first boot

```
board   : radxa-rock5b
cpu     : MIDR 412fd050 (Cortex-A55), entered at EL2, running at EL1
gic     : v3, GICD fe600000 GICR fe680000, ... interrupt lines
smp     : 4 CPUs online, runmask 0xf
```

If nothing is printed, U-Boot's last line says whether `booti` started the image. If the output stops after `gic`, the redistributor or the GIC system registers are the suspects. Running on one CPU (`smp : 1 CPUs online`) means the device tree was not found or PSCI refused. `gic : no redistributor for MPIDR ...` means `GICR_BASE`/`GICR_SIZE` do not cover that CPU.

## Testing the GICv3 code under QEMU

```sh
ICOUNT=1 ./run.sh virt3          # QEMU virt with gic-version=3, entered at EL2 like U-Boot does
EL2=0 ICOUNT=1 ./run.sh virt3    # entered at EL1
```
