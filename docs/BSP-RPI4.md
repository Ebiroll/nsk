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

## Not done

- USB (xHCI behind PCIe), GPIO and pin multiplexing beyond the one LED pin, the framebuffer, I2C, SPI.
- SD card: interrupts, DMA, four data lines, high speed, more than one block per command; card removal.
- Using the board's own MAC address: `/dev/board` reports it (from the firmware), io-net does not ask yet.
- Validate four-core startup, interrupts and cache maintenance on a physical Pi 4.
- Peripheral addresses are compiled in. CPU startup reads the device tree.

## Pi 5

The Pi 5's Ethernet is a Cadence GEM inside the RP1 chip, behind PCIe. `user/net/gem.c` drives it, relying on the firmware to leave PCIe and RP1 set up (`pciex4_reset=0`); see "Ethernet on the Raspberry Pi 5" in the README. Under QEMU it works; it has not run on a real Pi 5.
