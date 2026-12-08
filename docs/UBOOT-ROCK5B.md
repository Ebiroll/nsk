# ROCK 5B: U-Boot in SPI flash, booting NSK by itself

This puts U-Boot into the board's SPI flash, using the image that an Armbian SD card already carries, and makes it start NSK without a boot script on any card. It tries, in this order:

1. `nsk.bin` in the root of the SD card (FAT or ext4, first partition)
2. `nsk.bin` in the root of a USB drive
3. `nsk.bin` from a TFTP server on the PC
4. whatever U-Boot would have booted anyway (Linux on the card)

The device tree comes from SPI flash too, so a card or drive needs nothing but `nsk.bin`.

It was done on a ROCK 5B (board print "ROCK 5B v1.42") with Armbian's U-Boot 2026.04. The serial console is 1500000 baud, see [BSP-ROCK5B.md](BSP-ROCK5B.md).

**Type the long lines by hand, or paste one at a time and read each back.** At 1500000 baud a pasted line loses characters. Every step below has a check before anything is written.

## What is where in the flash (16 MiB)

| Offset | Size | What |
|---|---|---|
| 0 | 2 MiB | U-Boot (`u-boot-rockchip-spi.bin`) |
| set by U-Boot | 128 KiB | U-Boot's environment (`saveenv`) |
| 0xE00000 | 384 KiB reserved | the device tree `rk3588-rock-5b.dtb` |

The boot ROM tries SPI flash before the SD card. A bad image in flash therefore also stops the card's U-Boot from starting; getting out of that needs the maskrom button and `rkdeveloptool`. That is why step 1 proves the image is the right one first.

## 1. Check that the image on the card is the one that is running

Boot the Armbian card and stop at the `=>` prompt. The banner must say `Model: Radxa ROCK 5B`. The image is in the Armbian root file system:

```
ls mmc 1:1 /usr/lib
```

Look for a `linux-u-boot-...` folder (here `linux-u-boot-vendor-rock-5b-plus`, which despite its name is the build for the plain 5B too). It holds `u-boot-rockchip.bin`, the image written to the card, and `u-boot-rockchip-spi.bin`, the same build for SPI. Compare the first with what is on the card's sectors, which is what is running right now:

```
load mmc 1:1 0x2000000 /usr/lib/linux-u-boot-vendor-rock-5b-plus/u-boot-rockchip.bin
mmc dev 1
mmc read 0x4000000 0x40 0x4cec
cmp.b 0x2000000 0x4000000 ${filesize}
```

`0x4cec` is the file's size in 512-byte sectors (here 10082304 bytes); work it out again if `load` prints another size. The answer must be `Total of 10082304 byte(s) were the same`. Then the folder's SPI image is the same U-Boot that just booted this board.

## 2. Write U-Boot to SPI flash

```
sf probe
load mmc 1:1 0x2000000 /usr/lib/linux-u-boot-vendor-rock-5b-plus/u-boot-rockchip-spi.bin
sf update 0x2000000 0 ${filesize}
sf read 0x4000000 0 ${filesize}
cmp.b 0x2000000 0x4000000 ${filesize}
```

Go on only after `Total of 2119680 byte(s) were the same`; otherwise run `sf update` again. Then `reset`: the first lines must now say `Trying to boot from SPI` instead of `MMC2`. `*** Warning - bad CRC, using default environment` is normal until step 4.

## 3. Put the device tree in flash

Check that the place is empty (all `ff`), then write the file from the card:

```
sf probe
sf read 0x4000000 0xE00000 0x40
md.b 0x4000000 0x40
load mmc 1:1 0x12000000 /boot/dtb/rockchip/rk3588-rock-5b.dtb
sf update 0x12000000 0xE00000 ${filesize}
```

The file must be smaller than 0x60000 bytes (here 274079). To look at it afterwards, read to an address not used before and look at the bytes, which start with `d0 0d fe ed`:

```
sf read 0x6000000 0xE00000 0x40
md.b 0x6000000 0x20
```

Do not trust `cmp.b` on a buffer that an earlier `sf read` already filled: on this U-Boot it showed leftovers of the earlier read and reported differences that were not in the flash.

## 4. The boot order

```
setenv nsk_run 'booti 0x400000 - 0x12000000'
setenv nsk_pre 'pci enum; sf probe; sf read 0x12000000 0xE00000 0x60000'
setenv nsk_sd 'if load mmc 1:1 0x400000 /nsk.bin; then run nsk_run; fi'
setenv nsk_usb 'usb start; if load usb 0:1 0x400000 /nsk.bin; then run nsk_run; fi'
setenv nsk_net 'dhcp; setenv serverip 192.168.1.242; if tftpboot 0x400000 nsk.bin; then run nsk_run; fi'
setenv bootcmd 'run nsk_pre; run nsk_sd; run nsk_usb; run nsk_net; bootflow scan -lb'
setenv autoload no
setenv bootdelay 2
printenv
```

- `nsk_pre`: `pci enum` brings up PCIe, which NSK's Ethernet driver relies on; then the device tree is read from flash.
- `serverip` is the PC that runs the TFTP server (next section).
- `autoload no` keeps `dhcp` from fetching a boot file of its own from the router.
- To prefer the USB drive over the card, swap `run nsk_sd` and `run nsk_usb` in `bootcmd`.

Read the `printenv` output against the lines above. Try it without saving: `run bootcmd`. When NSK starts, reset, enter the lines again (they are lost at reset until saved), check them, and then:

```
saveenv
```

From then on the board starts NSK two seconds after power-on. Any key in those two seconds gives the `=>` prompt. One step alone can be run by hand, e.g. `run nsk_pre` and then `run nsk_net`.

## Serving nsk.bin from the PC (TFTP)

`tools/tftpd.py` is a read-only TFTP server that needs only Python 3:

```sh
make BOARD=rock5b
python3 tools/tftpd.py build/rock5b 192.168.1.242    # this PC's address on the board's network
```

It serves the build folder itself, so every new build is there at once. On Linux, port 69 needs root (`sudo`). Under WSL 2 run it with the Windows Python instead, because WSL has its own network:

```sh
python.exe tools/tftpd.py build/rock5b 192.168.1.242
```

The PC's firewall must let the requests in. `Loading: T T T T` and `Retry count exceeded` on the board mean it does not. On Windows, once, in a PowerShell started as administrator:

```
New-NetFirewallRule -DisplayName "TFTP for NSK" -Direction Inbound -Protocol UDP -LocalPort 69 -Action Allow
```

The server prints a line for every file it sends. `mini_dhcp.py` has the same TFTP server together with a DHCP server, for a cable straight from the PC to the board.

## If something goes wrong

- **A typing mistake got saved**: stop at `=>`, enter the line again, `saveenv`.
- **Back to U-Boot's own behaviour**: `env default -a` and `saveenv`.
- **NSK does not start, `Bad Linux ARM64 Image magic`** or a device tree error: write the device tree again (step 3).
- **No U-Boot at all after step 2**: hold the maskrom button while powering on and write the SPI image with `rkdeveloptool` over USB-C, as Radxa's documentation describes.
