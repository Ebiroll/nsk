# NSK on the BeagleY-AI

The BeagleY-AI is BeagleBoard.org's board with Texas Instruments' AM67A ("J722S"): four Cortex-A53, a GICv3, 4 GiB of RAM. `make BOARD=beagley` builds `build/beagley/nsk.bin` for it.

**State: runs in QEMU (46 of 46 self tests, 4 CPUs, serial shell). Not yet tried on the board.**

## What is used

Only the basic peripherals are started at boot.

| What | Where | Note |
|---|---|---|
| Console | main_uart0, 0x02800000, interrupt 210 (SPI 178) | the 3-pin debug header, 115200 baud as U-Boot leaves it; a 16550 with registers 4 bytes apart, the kernel's and `devc-ser`'s 8250 code |
| Interrupts | GICv3: distributor 0x01800000, redistributors 0x01880000 | |
| Timer | the generic timer, interrupt 30 | |
| CPUs | started with PSCI (SMC to TF-A), found from the device tree | |
| Memory | kernel at 0x82000000, page pool up to 0x99000000 | from 0x99a00000 the memory belongs to the R5F and C7x cores, TF-A and OP-TEE |
| Network | loopback only | `telnetd` and `sshd` run, reachable at 127.0.0.1 |

The addresses are those of the QNX BSP for the J722S EVM (`images/j722s-evm.build`: `devc-seromap -e -F 0x02800000,210`, and the ranges its startup reserves) and of Linux's `k3-j722s` device trees.

## What is not used yet

`boards/beagley.init.sh` becomes `/etc/init.sh` of the image. It lists the other devices with their addresses and interrupts, as commented-out commands: the SD slot (SDHCI at 0x0fa00000), the two USB controllers (xHCI at 0x31000000 and 0x31210000). None of them has been tried. Ethernet (CPSW3G at 0x08000000), I2C and SPI have no driver.

## The C7x DSP cores: devthames

`user/devthames.c` is the first step of a port of Linux's Thames driver (`drivers/accel/thames`, branch `thames-v4` of gitlab.freedesktop.org/tomeu/linux), which runs neural-network operations on the two C7x DSP cores. This step brings the cores up and attaches to their firmware; it runs no jobs yet.

What it does, for each core:

1. Asks TI's system firmware (TI-SCI, over the secure proxy at 0x4d000000, threads 12 and 13 of host 12) for the core's processor (0x30, 0x31) and whether its device (208, 268) is on.
2. If the core is on and answers the challenge below, it is used as it is. Otherwise it is switched off, and its firmware file, an ELF file, is copied into the core's memory (0xa3100000 or 0xa4100000, 15 MiB each).
3. Tells the system firmware the entry point (it must be on a 2 MiB boundary) and switches the device on.
4. Writes a random challenge into the megabyte the core shares with us (0xa3000000, 0xa4000000), rings the mailbox doorbell (0x29020000 queue 2, 0x29030000 queue 4) and waits up to 5 s for the firmware to echo it. The handshake record is then checked: interface version, the address the firmware was linked for, hardware id, DMA channels.
5. Registers `/dev/thames`; `cat /dev/thames` shows each core's state.

The kernel lets a privileged process map the board's `SHARED_MEM` range (0xa0000000 to 0xa6c00000, which Linux's device tree reserves for the R5F and C7x processors) as uncached memory; all other RAM stays unmappable.

The firmware files are built from gitlab.freedesktop.org/tomeu/thames-firmware with TI's C7000 compiler, and go into the image:

    make BOARD=beagley THAMES_FW=<directory with j722s-c71_0-fw and j722s-c71_1-fw>

(a directory named `firmware/` in the source tree is taken without being named). They become `/lib/firmware/...`; devthames also looks in `/sd/lib/firmware`, `/sd` and `/proc/boot`. Then, at the shell:

    runio /proc/boot/devthames          both cores; "1" or "2" for one of them
    runio /proc/boot/devthames 0 1      load the firmware anew although the cores run
    cat /dev/thames

Tested in QEMU only, where the machine plays the firmware's part (`tools/thames-standin-fw.py build/thames-fw` writes ELF files for that; they are of no use on the board). Not known from QEMU: whether the system firmware on the board gives host 12 the two processors without more ado, whether U-Boot has started the cores with other firmware, and whether the real firmware's segments all lie in the 15 MiB named above (a segment elsewhere is refused with a message that names it).

## Booting from U-Boot

Not tried on the board; this is how it should go. Put `nsk.bin` in the root of the SD card's FAT partition, stop U-Boot at its prompt on the debug header and type:

    load mmc 1:1 0x82000000 /nsk.bin
    booti 0x82000000 - ${fdtcontroladdr}

The device tree is U-Boot's own (`fdtcontroladdr`); NSK reads only the CPUs and the PSCI method from it. The image must be loaded at 0x82000000 (U-Boot's `kernel_addr_r`): the kernel runs only at the address it is linked for.

If nothing is printed after `booti`: the console must be main_uart0 (U-Boot's own console), and the kernel expects to be entered at EL2 or EL1 with the MMU off, as `booti` does.

## QEMU

The QEMU fork has a machine for it, `hw/arm/beagley_ai.c`: four Cortex-A53 entered at EL2, PSCI over SMC, the GICv3, the timers, main_uart0 and up to 2 GiB of RAM at the board's addresses. It makes a small device tree (memory, cpus, psci). Everything else of the SoC is absent; `-d unimp` logs accesses there.

    QEMU=~/work/qemu-stm32/build/qemu-system-aarch64 ./run.sh beagley
    QEMU=~/work/qemu-stm32/build/qemu-system-aarch64 tools/ci-test.sh beagley

What QEMU does not tell: whether U-Boot's device tree and memory layout on the real board are as assumed, and whether TI's UART behaves like the 16550 QEMU models (its extra registers, MDR1 and others, are left as U-Boot set them).

### Linux on the same machine

The machine also stands in for TI's system firmware (TI-SCI), two mailbox clusters and the two C7x DSP cores, far enough for Linux with the board's own device tree to boot to a shell and for the thames accelerator driver to start both cores and initialise. No DSP code runs. The test setup (kernel build, root filesystem, run script) is in `~/work/thames-qemu`, described in its README.md.
