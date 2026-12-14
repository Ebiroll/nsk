# Raspberry Pi 4 board support

What NSK has for the Pi 4 (BCM2711), and what is left. Everything here has been run on QEMU's `raspi4b` machine (the qemu-stm32 fork). On a real Pi 4 all of it works as well: boot, interrupt controller, timer, serial driver, and Ethernet with DHCP and the remote shell on a home network (1000 Mbit/s link).

## Run it

```sh
make BOARD=rpi4
QEMU=~/qemu-stm32/build/qemu-system-aarch64 ./run.sh rpi4
```

`run.sh` adds QEMU's user network and forwards host port 2323 to the guest's TCP port 23, so in a second terminal:

```sh
nc localhost 2323          # a second shell, over lwIP and the GENET driver
telnet localhost 2323      # the same, with key-by-key editing
```

`NET_PORT=0 ./run.sh rpi4` starts without the forwarding; `NET_PORT=4000` picks another port. QEMU must be built with slirp (`--enable-slirp`, package `libslirp-dev`).

## What exists

| Part | Where | State |
|---|---|---|
| Boot: Image header, EL2 → EL1, spin-table release of cores 1–3 | `src/boot.S`, `src/smp.c`, `boards/rpi4.h` | QEMU |
| Interrupt controller (GIC-400), generic timer | `src/gic.c`, `src/timer.c` | QEMU |
| Serial: PL011 UART0 on GPIO 14/15 | `user/devc-ser.c` (process), `src/uart.c` (kernel debug output) | QEMU |
| Ethernet: GENET v5 MAC, BCM54213PE PHY | `user/net/genet.c`, inside `io-net` | QEMU |
| TCP/IP: lwIP 2.2.1 (ARP, IPv4, ICMP, UDP, TCP, DHCP) | `third_party/lwip`, `user/net` | QEMU |
| SD card: SDHCI (EMMC2) driver, polled, one data line; FAT with FatFs; `/sd` | `user/fs`, `third_party/fatfs` | QEMU, real Pi 4 |
| LEDs, firmware mailbox (property tags), reboot by watchdog; `/dev/board` | `user/board.c` | QEMU (no LEDs there), real Pi 4 |
| SD card boot files | `sdcard/rpi4/config.txt`, `make BOARD=rpi4 sdcard` | untested; see "Booting on real hardware" in the README |

Addresses and interrupt numbers are in `boards/rpi4.h`.

## The network process, io-net

One process holds the driver and the stack, as QNX's io-pkt and io-sock do. See the comment at the top of `user/net/main.c`.

- lwIP runs with `NO_SYS = 1`: a single thread, the main loop, calls it. Interrupt pulses feed received frames in; a 100 Hz tick pulse runs lwIP's timers.
- The address comes from DHCP. QEMU's user network gives 10.0.2.15.
- Other programs reach the stack through sockets: see [SOCKETS.md](SOCKETS.md).

## The remote shell, telnetd

`user/telnetd.c` is an ordinary program using sockets. It listens on TCP port 23 and gives each connection (up to four) a terminal, `/dev/ttyp0` to `/dev/ttyp3`, with a shell on it. Programs started from that shell print to the connection too. `exit`, or closing the connection, ends the shell.

Exactly one side echoes, so nothing is shown twice:

| Client | What telnetd does |
|---|---|
| `nc`, a script, PuTTY "Raw" | The client sends whole lines and has shown them itself. No echo; output is passed through untouched (`\n` stays `\n`, 8-bit clean). |
| `telnet`, PuTTY "Telnet" | The client opens with option negotiation. telnetd answers `WILL ECHO`, `WILL SUPPRESS-GO-AHEAD`, then echoes and edits key by key (backspace, Ctrl-U, Ctrl-C) like the serial port. |

## The GENET driver

- Receive ring 16 (the default queue), transmit ring 0, 64 descriptors and 2 KiB buffers each, in DMA memory from `nsk_dma_alloc()`.
- Receive is interrupt driven (a pulse); the tick also polls, as a safety net. Transmit completion is not tracked beyond the ring's consumer index.
- The MAC address is the one left in the MAC's registers (QEMU puts it there). The Pi firmware booting from SD leaves none, and the driver then uses 02:4e:53:4b:00:01. The proper source is `local-mac-address` in the device tree.
- The MAC is taken out of reset (`SYS_RBUF_FLUSH_CTRL`) before any UMAC register is touched; on a real board, reading one earlier ends in an SError.
- Link state and speed are read from the PHY twice a second.

Two things were dictated by the QEMU model and should be rechecked on hardware:

1. **Transmit ring 0 instead of 16.** In the fork, `bcm2838_genet_tdma_ring_active()` in `hw/net/bcm2838_genet.c` tests the ring-enable register with the one-bit `GENET_DMA_CTRL.EN` field, so only transmit ring 0 can ever be active. That looks like a bug in the fork (the receive side uses `GENET_DMA_RING_CFG.EN`). Ring 0 is valid on real hardware too, so the driver simply uses it.
2. **A 64-byte status block in front of every transmitted frame.** The model always strips one. The driver therefore turns on `TBUF_64B_EN`, which makes real hardware expect it as well.

Expected work on a real Pi 4: the RGMII delay setting and PHY configuration (the driver assumes the PHY's reset defaults and "rgmii-rxid"), and cache handling is already covered by the DMA memory being uncached.

## The debug port (JTAG) and the header's pins

The BCM2711 has JTAG only, no SWD. `jtag on` puts it on the 40-pin header at run time, the same pins the firmware's `enable_jtag_gpio=1` would select at boot: GPIO 22-27 in their ALT4 function, with pull-ups on TRST and TMS so that an adapter that drives neither still finds the TAP out of reset. `jtag off` makes the six pins inputs with their reset pull-downs again. `jtag show` draws the header with them marked (a terminal with the kitty graphics protocol):

| signal | GPIO | header pin | wire |
|---|---|---|---|
| TMS | 27 | 13 | needed |
| TDO | 24 | 18 | needed |
| TCK | 25 | 22 | needed |
| TDI | 26 | 37 | needed |
| GND | | 20 (or 6, 9, 14, 25, 30, 34, 39) | needed |
| TRST | 22 | 15 | optional: it may stay open when it is pulled up (`jtag on` does that); the TAP is then reset over TMS |
| RTCK | 23 | 16 | optional: only for adaptive clocking, a fixed JTAG clock needs none |
| VTref 3.3 V | | 1 (or 17) | optional: only for an adapter that senses the target's voltage (J-Link, buffered FT2232H); not a supply |

Five wires are enough. `jtag show` draws the header with the needed pins ringed in red and the optional ones crossed with an X.

On the PC: `openocd -f interface/<adapter>.cfg -f board/rpi4b.cfg` (no system reset line: `reset_config trst_only` with TRST wired, else `none`), then gdb `target extended-remote :3333`, one port for each core. Tested with a Black Magic Probe (an ESP32-C3 running it, five wires: TMS, TCK, TDI, TDO, GND), which finds the four Cortex-A72 cores. Two things are needed: `enable_jtag_gpio=1` in `config.txt`, because the firmware also enables the debug port at boot, and without it the pins switched by `jtag on` give no TAP; and TRST pulled up, because that line leaves the pins pulled down, which holds the TAP in reset when TRST is not wired. `jtag on` after each boot sets the pull-ups, or `gpio=22,27=pu` in `config.txt` does it from boot. With both, `jtag off` and `jtag on` take the port away and give it back at run time.

`gpio` lists all 40 pins with what each is now (read from GPFSEL, the pull registers and GPLEV); `gpio show uart` (or `jtag`, `i2c`, `spi`, `pwm`, `pcm`, GPIO numbers) draws the header with those pins marked.

## USB and a USB disk

`start usb` starts `io-usb 0x600000000 0`, the USB server, and `devb-umass 0`, which serves a USB disk's FAT file system as `/usb`.

- **The controller** is a VIA VL805 (xHCI, 1106:3483) behind the BCM2711's PCIe bridge at `0xfd500000`. `io-usb` brings the bridge up itself ([user/devusb.c](../user/devusb.c), `pi4_pcie_setup()`): reset, link, the window from CPU `0x600000000` to PCI `0xf8000000`, and the window from PCI `0x4_0000_0000` to RAM, which is why every address the controller is given has `0x400000000` added. The reset loses the VL805's firmware on boards without an EEPROM for it, so the board server asks the VideoCore to load it again (`xhci-reset` written to `/dev/board`, mailbox tag `0x00030058`).
- **Interrupt and DMA:** the VL805's INTA is GIC interrupt 175; transfers go by DMA into a buffer of `io-usb`'s, 64 KiB at a time, and are copied from there into the reply (the kernel does not pass DMA pages as message data).
- **The disk** ([user/fs/umass.c](../user/fs/umass.c)): bulk-only transport with SCSI READ(10) and WRITE(10), 512-byte blocks, in transfers of 64 KiB. FatFs reads and writes a cluster at a time (16 KiB on this stick), so the driver reads ahead and writes behind. Reading: it keeps two runs of sectors, 64 KiB at first and twice as much each time a read goes on where a run ended, up to commands of 1 MiB (what Linux uses at super speed). Writing: clusters that follow one another are gathered into one command of 64 KiB, which goes to the disk when it is full, when a write starts elsewhere, and at `fsync()` and `close()`.
- **Big writes:** `write()` sends a file server up to 64 KiB in one message (`_IO_WRITE_BIG`, an NSK addition in `iomsg.h`); a server that does not know it gets the usual 480-byte messages. `devb-umass` takes it, `devb-sdmmc` does not yet.
- **Measured, one read** (`trace run hello_tracemark`, a SanDisk Ultra 32 GB at super speed): 64 KiB in one `read()` takes 3.3 to 4.3 ms the first time, 3.1 ms of it the stick delivering the data, and 0.12 ms when it is in the read-ahead. The command and the status phase take 23 µs each. The SD card driver, which polls, needs 4.3 to 5.3 ms for 4 KiB.
- **Measured, 100 MiB** (`runio diskbench 100`: written in 64 KiB calls, `fsync()`, read back and compared; four runs): writing 15 to 18 MB/s, reading 80 MB/s, and 126 MB/s in the first run after a boot. The same test on the SD card (`runio diskbench 1 1`): 0.4 MB/s and 0.9 MB/s. Before the write-behind and the big writes, writing to the stick was 0.1 MB/s. Writing is the stick's own limit: the trace shows it taking the data of a longer command at 8 MB/s. Figures others report for this stick family, on other systems: 67 to 160 MB/s reading, 10 to 37 MB/s writing.

## Not done

- USB devices other than a disk on the Pi 4 are untried (cameras, keyboards, the hub's own descriptor is not read); the framebuffer, I2C, SPI.
- SD card: interrupts, DMA, four data lines, high speed, more than one block per command; card removal.
- Using the board's own MAC address: `/dev/board` reports it (from the firmware), io-net does not ask yet.
- Validate four-core startup, interrupts and cache maintenance on a physical Pi 4.
- Peripheral addresses are compiled in. CPU startup reads the device tree.

## Pi 5

The Pi 5's Ethernet is a Cadence GEM inside the RP1 chip, behind PCIe. `user/net/gem.c` drives it, relying on the firmware to leave PCIe and RP1 set up (`pciex4_reset=0`); see "Ethernet on the Raspberry Pi 5" in the README. Under QEMU it works; it has not run on a real Pi 5.
