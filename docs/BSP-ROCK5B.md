# Radxa ROCK 5B (RK3588)

`make BOARD=rock5b` builds `build/rock5b/nsk.bin`, an arm64 `Image` that U-Boot starts with `booti`.

**State:** runs on a real ROCK 5B (first boot 2026-12-06). U-Boot 2026.04 (Armbian build, with TF-A v2.13) started it with `booti` at EL2; it printed `4 CPUs online`, `gic: v3` and passed all 46 self tests, with the 1.5 Mbaud console at the debug UART pins. The GICv3 code also runs as `BOARD=virt3` under QEMU. The SD slot (read-only ext4) and the Ethernet (a PCIe Realtek RTL8125, `user/net/rtl8125.c`, polled; link came up at 100 Mbit/s) work too. The driver relies on U-Boot having run `pci enum`, which also gives the chip's BAR2 (PCI 0x40100000, CPU 0xa_0010_0000). Not done: eMMC, Ethernet interrupts, and a clock setting: the cores run at whatever clock the boot loader left, so timings (a 6.2 us message round trip in the first run, against about 3 us on a Pi 4) say little yet.

**How it was started the first time.** The card in the SD slot was an Armbian one (U-Boot in the raw gap before its ext4 partition, which this U-Boot reads from `/boot/boot.scr`). Armbian itself did not boot (its root device name was wrong), but U-Boot did, so NSK was loaded by hand from a FAT USB stick and the Armbian card's own device tree, at the U-Boot prompt:

```
usb start
load usb 0:1 0x400000 /nsk.bin
load mmc 1:1 0x12000000 /boot/dtb/rockchip/rk3588-rock-5b.dtb
booti 0x400000 - 0x12000000
```

U-Boot here has `bootdelay` 0: to reach the prompt, hold a key down from before power-on. (`fdt_high` is not needed: NSK maps all RAM below 0xf0000000, so it finds the device tree where U-Boot puts it, near 0xecb83000. With only the first GiB mapped it saw no device tree and ran on one CPU.) A card prepared for a Raspberry Pi cannot carry the loader: its FAT partition starts at 4 MiB and Rockchip's U-Boot belongs at sector 16384 (8 MiB).

## What is different from the Raspberry Pis

| | Pi 4 / Pi 5 | ROCK 5B |
|---|---|---|
| Interrupt controller | GIC-400 (GICv2) | GIC-600 (GICv3): `GICR_BASE` in the board header selects the GICv3 code in `src/gic.c` |
| Console | PL011 | DesignWare 8250 (UART2 at 0xFEB50000, SPI 333 = interrupt 365): `UART_DW_BASE` selects it in `src/uart.c`, and init tells `devc-ser` with bit 16 of its irq argument |
| Baud rate | 115200 | 1 500 000, as U-Boot leaves it (NSK does not touch the divisor) |
| Started by | Pi firmware | U-Boot `booti`, at EL2, with TF-A providing PSCI (`smc`) |
| Load address | RAM base + `TEXT_OFFSET` | 0x400000 (U-Boot's `kernel_addr_r`). The image header has flag bit 3 set, so `booti` leaves the image where it was loaded instead of moving it to the start of RAM, where TF-A is |
| CPUs | 4 | 4 of 8: the boot CPU and the next three in the device tree (the Cortex-A55s). `MAX_CPUS` is 4 |
| Memory for processes | 896 MiB | all of the board's RAM that is free, 15.7 GiB on a 16 GB board: what the `/memory` node of U-Boot's device tree tells of, less the kernel image, the tree itself, what it reserves (`/reserved-memory`, the memory reservation block), and 0x08400000 to 0x0a200000, where OP-TEE goes if the boot loader includes it. The kernel maps every bank, also those above 4 GiB (1 GiB blocks). Pages come from the banks above 0xf0000000 first; the memory below is kept for what needs it: DMA buffers and contiguous memory. Without a device tree: to 0x08400000, about 120 MiB. The boot log's `ram     :` lines list the banks; `memfill <MiB>` fills and checks memory. |

Memory below the kernel (0 to 0x400000, where TF-A lives) is not mapped at all (`NO_MAP_BELOW_TEXT`), so that no access, not even a speculative one, reaches secure memory.

No driver for the LEDs yet. For the network, run `pci enum` in U-Boot before `booti` (boot.scr does); otherwise io-net says nothing answers and stays loopback only.

**The SD slot (`/sd`).** `devb-sdmmc` serves the card in the slot, read-only, through a driver for the RK3588's DesignWare SD controller (`user/fs/dwmmc.c`, registers at 0xfe2c0000). It takes the controller over as U-Boot left it (U-Boot has just read from the card: the card is selected, 4 bits wide, the clock is running), so it touches neither the clock tree nor the pins and does not start the card again. Consequences: it needs U-Boot to have used the card (a boot from USB or eMMC with the card unused is not enough), it does not know the card's size, it assumes an SDHC/SDXC card, and it is polled FIFO I/O with no DMA. Writing is not implemented. If the controller does not answer, the log shows `dwmmc: no answer.` with the controller's registers.

The server finds a partition on the card (MBR or GPT; FAT first, then ext2/3/4) and mounts it at `/sd`. The ext2/3/4 reader (`user/fs/ext4.c`) is read-only and needs no journal support to read a cleanly unmounted file system; it does not replay a journal, so after a crash it can show older data (the log says so). It handles 1 to 64 KiB blocks, extents and the old block maps, large directories, and symbolic links. It refuses inline data, encryption and a few other rare features. On the Armbian card of the first boot, `ls /sd/boot`, `cat /sd/boot/armbianEnv.txt` and so on show the Linux root file system. The reader is tested on the PC against images from `mke2fs -d` (ext2, ext3 and ext4, block sizes 1 to 4 KiB, 300 extents, sparse files, a 3,000-entry directory, symlinks) with `tools/ext4test.c`, and under QEMU through the emulated Pi 4 SD controller; the dw_mmc driver has run on the board: controller version 270a, a 32-bit FIFO, hold register on, and the Armbian card's 60 GB ext4 root file system listed and read under `/sd` (4 CPUs, 46 of 46 tests, the same boot).

## Booting

[UBOOT-ROCK5B.md](UBOOT-ROCK5B.md) describes how U-Boot was put into the board's SPI flash, with a saved boot order that starts NSK from the SD card, a USB drive or a TFTP server without any typing. What follows is the manual way.

You need U-Boot on the board (SPI flash or the card), mainline or Radxa's. Connect a 3.3 V USB serial adapter to the debug UART pins of the 40-pin header (pin 6 GND, pin 8 TX, pin 10 RX) and open it at **1500000** baud, e.g. `picocom -b 1500000 /dev/ttyUSB0`.

Copy `build/rock5b/nsk.bin` and the board's device tree (`rk3588-rock-5b.dtb`, from Linux or from Radxa's image) to a FAT or ext4 partition. At the U-Boot prompt (for an SD card, `mmc 1:1`):

```
load mmc 1:1 ${kernel_addr_r} nsk.bin
load mmc 1:1 ${fdt_addr_r} rk3588-rock-5b.dtb
booti ${kernel_addr_r} - ${fdt_addr_r}
```

- `kernel_addr_r` must be 0x400000, the address NSK is linked for. Check with `printenv kernel_addr_r`.
- No `fdt_high` is needed: NSK maps all RAM below 0xf0000000, so it finds the device tree wherever U-Boot puts it. Without a device tree NSK still boots, but on one CPU.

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
