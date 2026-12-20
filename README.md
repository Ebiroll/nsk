# NSK: a QNX-style microkernel proof of concept for AArch64 and RV32

A small, from-scratch microkernel that follows QNX Neutrino's design: priority-based preemptive scheduling, synchronous message passing, pulses, and interrupts delivered as events. It targets QEMU `virt`, Raspberry Pi 4 and 5, the Radxa ROCK 5B, the BeagleY-AI and ESP32-S31. It contains no QNX code. The kernel-call API in `include/neutrino.h` uses QNX's names and argument order, so the test programs read like QNX code.

The [ESP32-S31 port](docs/BSP-ESP32S31.md) runs the shared scheduler, IPC, synchronization and timer code on both RV32 HP cores. It boots directly from ROM, maps PSRAM into the kernel heap and provides a UART0 shell with a read-only IFS and message-based devices under `/dev`. It runs ELF programs from PSRAM and has a gdb server on a second serial port. A CPU1 worker provides XespV INT8 dense layers and INT8/INT16 dot products to both cores. Board profiles select the Mosaico display, microphone and camera module or an SDMMC host with FAT32. An optional image recognizes spoken yes and no with TensorFlow Lite Micro. Another has [Wi-Fi](docs/BSP-ESP32S31.md#wi-fi) with Espressif’s driver, WPA3 and sockets for programs. Run `make BOARD=esp32s31 test-both` to test with Espressif’s emulator and esp32sim, or `make BOARD=esp32s31 run` for the interactive shell. Physical ESP-Mosaico testing is pending.

The SMP kernel runs on up to four CPUs. QEMU `virt` and `virt3` pass 48 boot tests with four CPUs, and so does a physical ROCK 5B; the Pi machines of the QEMU fork (`raspi4b`, `raspi5b`) and a physical Raspberry Pi 4 (SMP builds 0.14, 0.15) passed the 46 there were before the math and C++ tests, and have not been run again since. The Pi 4 supports Ethernet, SSH and telnet, SD updates and trial boots (`tryboot`). The Raspberry Pi 5 runs on the board too (Ethernet, Wi-Fi, USB, I2C and SPI: see the commands below).

## What it is now, in one picture

```
 EL0   sh (serial)  sh (remote)  your programs   devc-ser       telnetd       io-net
       --------------------------------------   PL011 driver   TCP port 23   lwIP + GENET driver
        printf/read/write/open/socket            /dev/ser1      /dev/ttypN    /dev/socket
        = messages
 ------------------------------ svc -----------------------------------------------------
 EL1   NSK microkernel: threads, scheduling, messages, pulses, sync objects,
       address spaces, interrupts as pulses, path manager, IFS server, ELF loader
```

## Quick start

```sh
# needs clang, ld.lld, llvm-objcopy (LLVM 14 or newer) and qemu-system-aarch64
# Ubuntu: sudo apt install clang lld llvm      (optional: gdb-multiarch telnet)
make BOARD=rpi5                                  # or virt / virt3 / rpi4 / rock5b / beagley
QEMU=~/qemu-stm32/build/qemu-system-aarch64 ./run.sh rpi5     # also with Ethernet: nc localhost 2323
# quit QEMU: Ctrl-A x
```

On the Pi 4 machine there is also a remote shell: `./run.sh rpi4`, then `nc localhost 2323` or `telnet localhost 2323` in a second terminal (QEMU needs slirp; see [docs/BSP-RPI4.md](docs/BSP-RPI4.md)). `PCAP=genet.pcap ./run.sh rpi4` also writes the network traffic to a capture file for Wireshark. `MEM=4G ./run.sh virt` gives the `virt` machines more than their 512 MiB; the kernel takes its memory from the device tree.

Stock QEMU 8.x runs `virt` with `./run.sh virt` (four CPUs by default). Set `SMP=1`, `2`, `3` or `4` to choose the CPU count on `virt`. The fork also runs the Pi machines. The boot banner reports the online mask. A four-core boot prints `4 CPUs online, runmask 0xf`.

The self tests measure time (sleep, preemption, priority inheritance, and deadlines for the test processes). QEMU normally runs on the host's clock, so on a host with fewer free cores than the guest has CPUs, the vCPUs get descheduled and these tests fail at random. `ICOUNT=1` gives a deterministic 1 GHz virtual clock (`-icount shift=0,sleep=off`: one instruction per nanosecond, idle time skipped). With it, all tests pass on a 2-core host:

```sh
ICOUNT=1 SMP=4 ./run.sh virt
ICOUNT=1 QEMU=~/qemu-stm32/build/qemu-system-aarch64 ./run.sh rpi4
```

`-icount` runs every vCPU on one host thread, so the guest is slower in wall-clock time.

`./run.sh virt3` runs `virt` with a GICv3 instead of a GICv2, entered at EL2 as U-Boot boards are (`EL2=0`: at EL1). It tests the interrupt code the Radxa ROCK 5B (RK3588) needs. `make BOARD=rock5b` builds for that board, which boots on hardware (4 CPUs, 48 of 48 tests, serial console; its SD slot is read as `/sd`, and its Realtek RTL8125 Ethernet is polled; U-Boot must have run `pci enum` first): see [docs/BSP-ROCK5B.md](docs/BSP-ROCK5B.md). Its NPU runs the convolutions of TensorFlow Lite models (`net_run --use_npu`, MobileNet V1 in 5.5 ms on its three cores; the driver is the server `devrocket`, `/dev/rocket`), and `rkboard` serves `/dev/board` (`clock`, `reboot`). `detect` finds people and things in the pictures of a USB camera (SSD MobileNet V1, 3.6 pictures a second with the NPU) and shows the picture in a terminal that has the kitty graphics protocol. `skeleton` does the same with a pose model (PoseNet, TensorFlow's open one, float, on four cores: 0.6 s a picture) and draws each person's skeleton; `santa` puts a red hat on every head instead. Rockchip's own RKNN runtime runs on NSK as well, loaded from files into a program, with a second NPU driver, `devrknpu`: MobileNet V1 in 1.6 ms on three cores, and `santa_rknn` with its pose model in 14 ms where `santa` takes 0.6 s ([docs/RKNN.md](docs/RKNN.md)). For Acconeer's A121 radar sensor on SPI there is the layer its closed library needs, and an SPI driver for the Pi 4; not yet run with a sensor ([docs/A121.md](docs/A121.md)). On every board `cat /proc/cpuinfo` lists the running cores in Linux's arm64 form (features decoded from each core's ID registers): see [docs/NN.md](docs/NN.md).

`make BOARD=beagley` builds for the BeagleY-AI (TI AM67A): the basic peripherals (console, GICv3, timers, four CPUs) and `devthames`, which starts the two C7x DSP cores and attaches to their Thames firmware; tested in QEMU with a `beagley-ai` machine added to the QEMU fork (`QEMU=... ./run.sh beagley`), not yet on the board: see [docs/BSP-BEAGLEY.md](docs/BSP-BEAGLEY.md).

### Debugging

```sh
./run.sh rpi5 gdb                                # QEMU waits on :1234
gdb-multiarch -x gdbinit build/rpi5/nsk.elf      # breaks at kmain and exc_bad
```

### Ethernet on the Raspberry Pi 5

The Pi 5's Ethernet is a Cadence GEM inside the RP1 I/O chip, which sits behind PCIe. `user/net/gem.c` drives it, written from the register layout and bring-up order of the QNX BSP's `devnp-cgem`. io-net picks the driver from its start arguments: GENET on the Pi 4, GEM on the Pi 5.

NSK does not bring PCIe up itself. It relies on the firmware leaving the link and RP1's address windows in place, which `pciex4_reset=0` in `config.txt` asks for (it is in `sdcard/rpi5/config.txt`; under QEMU it is the machine option `pcie2-preinit=on`, which `run.sh rpi5` passes). Then RP1's peripherals are at 0x1f_0000_0000. The driver takes the PHY out of reset through RP1 GPIO 32 and reads from the PCIe controller where RP1 sees the board's RAM, since its descriptors and buffers are addressed from RP1's side.

If RP1 does not answer, reading it is a fault. So init first sends a throw-away process, `probe`, to read one register; if that process is killed, the boot log shows the short fault report and NSK continues with loopback only.

RP1's interrupts are not wires to the CPU. RP1 sends each as a PCIe MSI-X message, a write to a doorbell address that belongs to the BCM2712's MIP block, which raises interrupt 160 + n at the GIC. `user/net/rp1.c`, after the BSP's `msix-rp1`, sets that chain up for the Ethernet line (RP1 interrupt 6, GIC 166): the PCIe inbound window for the doorbell, the MIP's routing, RP1's MSI-X table, and RP1's per-line enable with acknowledgement. The kernel programs the GIC line as edge triggered when the driver asks for it (`NSK_INTR_FLAGS_EDGE` to `InterruptAttachEvent`). If any step fails, io-net says which and polls every 10 ms instead.

**State:** works under QEMU (`./run.sh rpi5`): link, DHCP, the telnet and SSH shells, interrupt driven (a shell command over the network answers in about 0.4 ms). Not run on a real Pi 5. Known gaps: the MAC address is whatever the MAC already holds, else 02:4e:53:4b:00:05; and RP1's Ethernet clock is assumed to be running as the firmware left it. The Pi 5 has no SD card or LED support in NSK yet, so no `/sd`, no network update, and SSH logins there are open.

### SSH

`sshd` gives the same remote shell as telnetd, encrypted, on port 22:

```sh
ssh 192.168.1.135            # any user name: NSK has no users
```

It is our own small server (`user/ssh`), not a port of OpenSSH, which needs far more of POSIX than NSK has. It speaks one modern set of algorithms, which every current OpenSSH client offers: curve25519-sha256 key exchange (strict), an ssh-ed25519 host key, and the chacha20-poly1305@openssh.com cipher. The elliptic-curve code and Poly1305 are TweetNaCl (public domain, `third_party/tweetnacl`); SHA-256, ChaCha20 and the protocol are ours.

| File on the card | What it is |
|---|---|
| `/sd/ssh/host_key` | the board's key, made at the first start and kept. Without a card a new one is made at every boot, and the client complains that the host has changed |
| `/sd/authorized_keys` | who may log in: ed25519 public keys, one per line, as in `~/.ssh/id_ed25519.pub`. It is in the card's top directory so that it can be made with the card in a PC; `authorized_keys.txt` there and `/sd/ssh/authorized_keys` are read as well, and Windows line endings are fine. **Without any of these files anyone may log in**, as with telnet; sshd's start-up line says which applies. The files are read at every login, so a new key works at once |

To put your key there over the network, from the PC: `tools/netupdate.py 192.168.1.135 ~/.ssh/id_ed25519.pub --name authorized_keys --no-reboot`. That replaces the whole file (the previous one is kept as `authorized_keys.old`), so for several people, or with browsers paired for the WebRTC viewer (`user/webrtc/README.md`), put all their lines in one file first.

From a Chromebook: in the Terminal app choose "Add SSH", and as the command give `ssh nsk@192.168.1.135` (any user name). With open logins that is all. With a key file on the card, make a key in the Linux container (`ssh-keygen -t ed25519`, then `cat ~/.ssh/id_ed25519.pub` is the line for `authorized_keys`) and either run `ssh` from the Linux terminal or import `~/.ssh/id_ed25519` under "Identity" in that dialog. Leave "Mount Path" empty: it needs sftp, which sshd does not have.

**Locking the board down.** As delivered, anyone on the network can log in. To change that:

1. Put the public keys of the people who may log in into `authorized_keys` in the card's top directory (see the table above). Only ed25519 keys; make one with `ssh-keygen -t ed25519`.
2. That file is the switch. From the next connection on, sshd lets in only holders of those keys, and telnetd refuses every connection from another machine with the line "telnet is off on this board". Nothing has to be restarted.
3. `tools/netupdate.py` notices and goes through your `ssh` client instead, so your key must be in the file.
4. The first time you connect, compare the fingerprint your client shows with the one sshd prints at start (`sshd: host key fingerprint SHA256:...`, on the serial console or in `dmesg`).

What that does not cover: the serial console has no login, and whoever holds the SD card holds the system. `recv`, `sendfile` and the gdb server (`debug`) open an unprotected, unencrypted port for as long as the command runs, so only a logged-in user can open them, but anyone can then connect; `netupdate.py` therefore compares a checksum before it replaces the image. To open the board again, delete the key file.

**SSH from anywhere.** A board at home sits behind a router that lets connections out but not in. So the board makes the connection: it calls out to a small relay on a machine with a public address, and you reach the board by connecting to that machine. Nothing is opened in the home router.

1. Lock the board down first (above). The tunnel refuses to start without a file of authorized keys, because it puts the SSH server on the Internet.
2. On a machine with a public address (a small VPS will do), run the script from this repository; it needs only Python 3:
   `tools/tunnel-server.py --token SECRET` (it listens on port 7000 for the board and 2222 for you; open those two in that machine's firewall).
3. On the board's SD card, make `/sd/tunnel.conf` with one line, `<address of that machine>:7000 SECRET`, and reboot or type `start tunnel`. The address is a number: NSK has no name resolver yet. `dmesg` then shows `relay: tunnel up`.
4. From anywhere: `ssh -p 2222 nsk@<address of that machine>`.

The relay machine only copies bytes. SSH's encryption and its host key check run end to end between your client and the board, so the machine in the middle sees ciphertext, and a fake board would be noticed by the changed host key. The token only keeps strangers from occupying the board's place. While the tunnel waits, the server sends a line every 30 seconds so that the routers on the way keep the connection; if they stop arriving, the board connects again. One connection at a time goes through the tunnel.

Two other ways, with their costs: forwarding a port on the home router to the board's port 22 needs no extra machine but exposes this small, unaudited SSH server directly to every scanner on the Internet. Services such as Tailscale, ngrok or a WebRTC data channel need TLS, WireGuard or DTLS and ICE on the board, which NSK does not have.

Limits: an interactive shell only (no `ssh host command`, no scp or sftp, no port forwarding); public-key logins with ed25519 keys only, no passwords; the connection ends when the client wants new keys (after about 1 GB). Random numbers come from the Pi 4's hardware generator through the board server (`/dev/random`); where there is none, as under QEMU, sshd says so and its keys are weak. telnetd is still started, for boards without keys and for the self tests.

Under QEMU the port is forwarded as `NET_PORT + 3`: `ssh -p 2326 localhost`.

### Debugging on the board

Three tools, all usable over the network, so they also work on real hardware where there is no QEMU to attach gdb to. All three have been used on a real Pi 4, from a PC on the same network.

**The log.** `dmesg` in any shell prints everything that went to the console since boot: the boot messages, the self test results and every crash report. Nothing is lost when the serial cable is not connected.

**gdb, live.** In a shell on the board:

```
nsk# debug /proc/boot/hello
pdebug: pid 20 (hello) is stopped; waiting for gdb on port 2345:
```

and on the PC, with the unstripped program from the build directory:

```sh
gdb-multiarch build/rpi4/user/hello -ex "target remote 192.168.1.135:2345"
(gdb) break main
(gdb) continue
(gdb) next          # also: step, stepi, bt, info registers, print, x, Ctrl-C, kill
```

The program's output appears in the shell that started it. All threads of the program stop and run together; FP registers are not shown. If the program faults, gdb stops at the faulting instruction instead of the kernel ending the process. Under QEMU the port is forwarded as `NET_PORT + 2` (2325 by default).

**Core files.** On a Pi 4 with an SD card, `dumper` runs. When a program faults, the kernel still prints its report, and dumper then writes `/sd/core/<name>.core` before the process is ended, and the system log, with that report in it, as `/sd/log/<name>.log`. Both directories are created when first needed. At every boot dumper also saves the boot log as `/sd/log/boot.log`, keeping the one before as `boot.old.log`; `dmesg name` with a bare name writes to `/sd/log` too. Fetch a core file and open it with the program it belongs to:

```
nsk# sendfile 2300 /sd/core/crash.core                # on the board
$ nc 192.168.1.135 2300 > crash.core              # on the PC
$ gdb-multiarch build/rpi4/user/crash crash.core
(gdb) bt
(gdb) info threads
```

The file is an ELF core in Linux's aarch64 layout: the registers of every thread and all of the process's memory.

### When a program crashes

The kernel prints the registers, the call chain (from the frame pointers) and a line to paste on the host, which turns the addresses into functions and source lines:

```
*** exception in thread 14 (crash, pid 13, EL0): ESR=9200000f (data abort) ELR=4000b4 FAR=ffffff8000200000
...
*** decode with: llvm-addr2line -fpe build/rpi5/user/crash 4000b4 4000ac 400740
bad at user/crash.c:13
```

Programs are built with `-g` and frame pointers; the copies inside the image are stripped, the ones under `build/<board>/user/` keep the debug information. Faults in kernel threads get the same report, against `nsk.elf`.

## Booting on real hardware

**Hardware results.** A Raspberry Pi 4 Model B booted NSK from SD with these steps; the first single-core build passed 44 tests, the SMP builds pass all 46. With an Ethernet cable to a home router, `io-net` brings the link up at 1000 Mbit/s and gets an address by DHCP; `ping` and the remote shell on port 23 work from another machine. The Pi 5 has not been tried at all.

There is no separate IFS file to install. The image filesystem is linked into the kernel, so the one file `build/rpi4/kernel8.img` (Pi 4) or `build/rpi5/kernel_2712.img` (Pi 5) is the whole system, in the place where a QNX BSP has `ifs-rpi4.bin`. On the card it is called `nsk-rpi4.img` or `nsk-rpi5.img`: a Raspberry Pi OS card already has a `kernel8.img`, which is Linux. The Pi firmware loads it from the FAT partition of the SD card, exactly as it loads a QNX IFS or a Linux kernel.

### 1. Collect the files

```sh
make BOARD=rpi4 sdcard        # or BOARD=rpi5
```

This builds the image and fills `build/rpi4/sdcard/` with everything the card needs. The firmware files are downloaded once from `github.com/raspberrypi/firmware` (release `FW_TAG` in the Makefile) into `build/firmware/`.

| Pi 4 | Pi 5 | What it is |
|---|---|---|
| `nsk-rpi4.img` | `nsk-rpi5.img` | NSK with its IFS (named by `kernel=` in `config.txt`) |
| `config.txt` | `config.txt` | from `sdcard/<board>/`: which file to load, where, and the serial port |
| `start4.elf`, `fixup4.dat` | - (in the board's EEPROM) | the firmware that loads the kernel |
| `bcm2711-rpi-4-b.dtb` | `bcm2712-rpi-5-b.dtb` | device tree. NSK does not read it, but the firmware will not start without one |
| `overlays/disable-bt.dtbo` | - | puts the PL011 UART on the GPIO header instead of Bluetooth. Without it there is no output |

### 2. Prepare the card

The card needs one FAT32 partition (MBR partition table). A card that already boots Raspberry Pi OS has one, called `bootfs`; a new card usually comes formatted that way too. Otherwise, on Linux, with the card as `/dev/sdX` (check with `lsblk`; **everything on it is erased**):

```sh
echo 'type=c' | sudo sfdisk /dev/sdX
sudo mkfs.vfat -F 32 -n NSK /dev/sdX1
```

On Windows, "Erase (format as FAT32)" in Raspberry Pi Imager does the same for cards of any size.

### 3. Copy the files

```sh
sudo mount /dev/sdX1 /mnt
sudo cp -r build/rpi4/sdcard/. /mnt/
sudo umount /mnt
```

Keep the `overlays` directory as a directory. Under WSL the card is easier to reach from Windows: `explorer.exe build/rpi4/sdcard` opens the directory, then copy its contents to the card's drive.

To put NSK on a card that holds Raspberry Pi OS (or a QNX BSP), copy only `nsk-rpi4.img` (or `nsk-rpi5.img`) and `config.txt`, after saving the card's own `config.txt` under another name. The firmware files there are already the right ones, and copying the saved file back boots the old system again.

### 4. Connect the serial port

115200 baud, 8N1, no flow control, 3.3 V levels (a 5 V adapter damages the board).

| Board | Where | Wiring |
|---|---|---|
| Pi 4 | GPIO header | pin 6 = ground, pin 8 (GPIO14) = board transmits, to the adapter's RX; pin 10 (GPIO15) = board receives, to the adapter's TX |
| Pi 5 | 3-pin debug connector between the HDMI ports | Raspberry Pi Debug Probe, or any 3.3 V adapter with the matching plug |

Then `picocom -b 115200 /dev/ttyUSB0` (or PuTTY on the COM port) and switch the board on. The firmware prints a few lines of its own first (`uart_2ndstage=1`), then NSK prints its banner, runs the self tests and gives the `nsk#` prompt, as under QEMU. On a Pi 4 with an Ethernet cable and a DHCP server on the network, `io-net: address a.b.c.d` appears and `telnet a.b.c.d` gives a second shell.

### After the first boot: new images over the network

Once NSK runs on a Pi 4 or Pi 5 with Ethernet, the card can stay in the board. The SD card server mounts the card's FAT partition as `/sd`, and a script on the PC sends the new image to it and reboots the board. The script starts the two servers it needs if they are not running:

```sh
make BOARD=rpi4                           # or BOARD=rpi5
tools/netupdate.py 192.168.1.135          # the address io-net printed
```

The script asks the board which one it is (`cat /dev/board`; `--board rpi4|rpi5` says it instead) and sends `build/rpi4/kernel8.img` as `nsk-rpi4.img` or `build/rpi5/kernel_2712.img` as `nsk-rpi5.img`, the names in `sdcard/*/config.txt`. It warns if `config.txt` on the card boots another file. It uses telnet, or your `ssh` client when the board has keys (`--ssh-option OPT` passes `-o OPT` to ssh). On a ROCK 5B (it finds that from the kernel's log, or `--board rock5b`) it sends `build/rock5b/nsk.bin` as `nsk.bin`, the file U-Boot loads from the card's root; this needs a FAT card, an ext4 one is read-only.

What it does, using the remote shell: `recv` stores the file as `/sd/nsk-rpi4.new`; `sum` reads it back from the card and the script compares size and CRC-32 with its own; only then `mv` makes it `nsk-rpi4.img`, keeping the previous image as `nsk-rpi4.old`; `reboot`. On the Pi 5 the board server (`user/board.c`) runs too, started by init: `reboot`, `shutdown`, `clock`, `temp` and `/dev/random` as on the Pi 4 (its LEDs are not driven yet), and `fan`. `--no-reboot` leaves out the last step, and `image --name file` sends any other file. If a new image does not boot, put the card in the PC and rename `nsk-rpi4.old` back, or send new images with `--tryboot` (below) so that this is never needed.

The board server turns the green LED on and the red one off when it starts.

### ROCK 5B: serving nsk.bin to U-Boot (TFTP)

On the ROCK 5B, U-Boot can fetch `nsk.bin` from the PC, so a new build needs no card or stick. `tools/tftpd.py` is a read-only TFTP server that needs only Python 3 and serves the build folder as it is:

```sh
make BOARD=rock5b
python3 tools/tftpd.py build/rock5b 192.168.1.242    # this PC's address; on Linux with sudo (port 69)
```

Under WSL 2 start it with the Windows Python (`python.exe tools/tftpd.py ...`), since WSL has a network of its own. The PC's firewall must let UDP port 69 in; `Loading: T T T` on the board means it does not. On Windows, once, in an administrator PowerShell:

```
New-NetFirewallRule -DisplayName "TFTP for NSK" -Direction Inbound -Protocol UDP -LocalPort 69 -Action Allow
```

At the U-Boot prompt, with the device tree already at 0x12000000:

```
pci enum
setenv autoload no
dhcp
setenv serverip 192.168.1.242
tftpboot 0x400000 nsk.bin
booti 0x400000 - 0x12000000
```

[docs/UBOOT-ROCK5B.md](docs/UBOOT-ROCK5B.md) puts U-Boot and the device tree into the board's SPI flash and saves a boot order (SD card, USB drive, then this TFTP server), so that all of this happens by itself at power-on.

### Pi 5: clock, temperature and fan

The board server talks to the Pi 5's firmware through its mailbox (at `0x10_7c01_3880`; unlike the Pi 4 it takes plain physical addresses, as the QNX BSP's `mbox` utility shows), and drives the fan on the fan connector: RP1's PWM1 channel 3, set up as the QNX BSP's `fan` driver does. The fan's pin, GPIO45, is switched to that PWM channel with a pull-down first (QNX's `gpio-rp1 set 45 a0 pd`); the firmware does not do it, and without it the fan does not turn whatever the PWM is set to. The board server prints the pin's registers before and after on the serial console.

```
temp              temperature 52.3 C, cores 2400 MHz, throttled 0, fan auto 75/255
clock 1500        the cores at 1.5 GHz (the firmware's limits apply; with
                  force_turbo=1 in config.txt it keeps them at 2400 MHz, and says so)
fan 128           the fan at half speed; 0 off, 255 full; also on, off
fan auto          by temperature (the default): Linux's steps for the Pi 5,
                  0 below 50 C, 75 from 50, 125 from 60, 175 from 67.5, 250 from 75,
                  each step kept until 5 C below where it was taken
cat /dev/board    raspberrypi5, revision .., MAC .., 52.3 C, .., fan auto 75/255
```

On the board: `temp` works. Under QEMU: temperature, clock, and the PWM and pin settings.

### Trying a new image once (tryboot)

A bad image sent the normal way needs the card in a PC. The firmware has a one-shot flag for this (the Raspberry Pi documentation calls it [tryboot](https://www.raspberrypi.com/documentation/computers/config_txt.html)): when it is set, the next start reads `tryboot.txt` instead of `config.txt`, and the firmware clears the flag before it starts what that file names. A crash or reset after it, or a power cycle, therefore brings back `config.txt` and the old kernel.

```sh
tools/netupdate.py 192.168.1.135 --tryboot
```

This sends the image as `/sd/nsk-try.img` (not the file `config.txt` names), makes `/sd/tryboot.txt` from `config.txt` with only the `kernel=` line changed (an existing `tryboot.txt` is left alone), and restarts the board with `reboot tryboot`. If the new kernel comes up and behaves, send it again without `--tryboot` to make it the normal one. `--name` changes the file name used on the card.

By hand, on the board: `reboot tryboot` (or `reboot 0 tryboot`, the form Linux uses; the partition number must be 0) or `shutdown tryboot`. The board server sets the flag by posting the firmware mailbox tag `0x00038064` ("set reboot flags", bit 0 = tryboot) and then resets as usual; if the firmware refuses the tag, nothing reboots. That tag is not in the public firmware documentation: it is the one the Raspberry Pi Linux kernel uses.

Checked on a real Pi 4: a trial image reported `nsk 0.15-try` after `reboot tryboot` (the serial log shows the firmware reading `tryboot.txt` and loading `nsk-try.img`), and the next plain `reboot` started the normal kernel again. Not checked: `shutdown tryboot`. On a Pi 4 Model B revision 1.0 or 1.1 the flag is kept in the EEPROM, which must then not be write-protected. On the Pi 5 the board server sets the same flag through the same mailbox tag; that is untried on the board.

Under QEMU: `tools/mksd.sh sd.img` makes a card image (after `make BOARD=rpi4 sdcard`; `BOARD=rpi5 tools/mksd.sh` for the Pi 5), `SD=sd.img ./run.sh rpi4` uses it, and `tools/netupdate.py localhost --shell-port 2323 --connect-port 2324` talks to it (`--ssh-port 2326` for ssh). Checked that way on rpi5: telnet, then ssh once a key file was there, the board detected, and the reboot.

**State:** works on a real Pi 4. `tools/netupdate.py` sent a 594 kB image in 2.1 s, the board read it back from its 64 GB card with a matching CRC, swapped it in, rebooted and came up running it. The board server reports the board's revision, real MAC address, temperature and SD clock (100 MHz), and switches both LEDs. One thing is open: an earlier image that started both servers from init, at the same time as io-net, came up without Ethernet, and there was no serial output to see why. Started later, from a shell, both work, so that is how they are started for now; shells have I/O privilege for it.

### If it does not work

- **Nothing at all on the serial port:** wiring (RX and TX swapped), or `overlays/disable-bt.dtbo` missing on a Pi 4. The green LED blinking in a pattern means the firmware did not find its files.
- **Firmware lines but nothing from NSK:** the kernel did not get as far as `uart_init`. (On the Pi 4 it does.)
- **Garbage after the firmware lines:** the baud rate. The kernel keeps the firmware's divisor when the UART is already running and prints a `uart    :` line saying so; without that line it computed one from the UART clock in `boards/<board>.h`, which may be wrong. `rpi5.h` has 44236800 Hz from the QNX BSP, while the Raspberry Pi device tree says 9216000 Hz for the same UART; try that value.
- **Tests fail on timing:** the limits were tuned under QEMU.
- **No network on the Pi 4:** see "The GENET driver" in [docs/BSP-RPI4.md](docs/BSP-RPI4.md) for what was dictated by the QEMU model. The firmware does not leave a MAC address in the MAC's registers when it boots from SD, so the driver uses a fixed one, 02:4e:53:4b:00:01; two boards on one network would clash.

## Shell commands

| command | what it shows |
|---|---|
| `ps` | threads, priorities (`*` = inherited), states, stack size, `fp` = owns an FP context, CPU time; registered names; switch counts and free memory |
| `top` (or `htop`) | a live, htop-style view, redrawn every second: a bar per CPU (what that CPU's idle thread did not use), bars for process memory and kernel heap, then the threads, busiest first, with their CPU share since the last redraw and the CPU each runs on (`ON`, with `=` if the thread is pinned to it). Enter quits. Needs a terminal that understands ANSI escapes (ssh, telnet, any serial terminal) |
| `free` | memory: the page pool processes draw from (about 890 MiB on the Pi boards) and the kernel heap, each as total, used and free; threads and processes |
| `clock [<MHz>]` | Without a number: the cores' clock now and the range allowed (every board with `/dev/board`; on the ROCK 5B it is fixed). Pi 4/5: set the frequency of the cores, e.g. `clock 1500`. Left alone, the firmware runs them at 1500 MHz for about the first minute and at 600 MHz from then on, which keeps the board cool and makes it two and a half times slower; `cat /dev/board` shows the frequency and the temperature |
| `send <text>` | `MsgSend` to the echo server, which replies with the text in upper case |
| `bench` | 1000 message round trips |
| `spin <prio> <ms>` | busy RR thread. `spin 5 3000` runs under the console (priority 20). `spin 25 3000` starves the console until the thread exits. |
| `ls [dir]`, `cat <file>` | browse the image filesystem |
| `start board`, `start sd` | Pi 4: start the board server (`/dev/board`: LEDs, `reboot`, `shutdown`) or the SD card server (`/sd`) again after a `slay`. Both are started at the end of the boot |
| `run <file> [a0 [a1]]` | run an ELF program from the IFS as an EL0 process: `run /proc/boot/hello`, `run /proc/boot/threads`, `run /proc/boot/kitty` |
| `slay <name\|pid>` | end a process and everything it holds, by name (every process of that name, except the shell you type in) or by pid from `ps` |
| `cp <from> <to>`, `mv <from> <to>`, `rm <file>`, `mkdir <dir>` | copy, rename, delete, make a directory. Only `/sd`, the SD card, can be written |
| `sum <file>` | size and CRC-32 of a file (the CRC of zlib and `python3 -c "import zlib..."`) |
| `recv <port> <file>` | wait for one TCP connection and store what it sends: on the other machine `nc <address> <port> < file` |
| `dmesg [file]` | the system log: everything that went to the console since boot, kernel crash reports included (128 KiB are kept). Works in a remote shell too; with a file name it is saved, e.g. `dmesg /sd/boot.log` |
| `debug [-p <port>] <file> [a0 [a1]]` | run a program under the gdb server (port 2345), stopped at its first instruction; `debugio` the same with I/O privilege, for a driver such as `devusb`; see "Debugging on the board" |
| `usb`, `usb camera`, `usb l515`, `usb stop` | USB as in QNX: `io-usb`, the USB server (one per controller, started by init on the Pi 5), owns the controller; drivers are separate processes that get their device from it, one driver per device. `usb` lists the devices and which driver has each; `usb camera` and `usb l515` start the video driver `devu-uvc` (pictures on TCP port 5151, depth frames on 5150; for the L515 also its calibration and motion sensor on 5152), `usb stop` ends it. See [docs/L515.md](docs/L515.md) |
| `i2c scan`, `i2c read <addr> <reg> [n]`, `i2c write <addr> <reg> <byte>...`, `spi loopback`, `spi <device> <byte>...` | Pi 5: the header's I2C bus (`/dev/i2c1`, pins 3 and 5) and SPI bus (`/dev/io-spi/spi0/dev0` and `dev1`, from `/etc/system/config/spi/spi.conf`). The drivers `i2c-rp1` and `spi-rp1` are built as in QNX (`i2c-master` with hardware functions; the SDP 8.0 SPI framework with `io-spi` compiled in) and clients use QNX's calls: `devctl()` with `DCMD_I2C_...` and `DCMD_SPI_...`, `smbus_...`, `read()`, `write()`. `run wittypi` reads a Witty Pi 5 HAT. See [docs/I2C-SPI.md](docs/I2C-SPI.md) |
| `start fbdraw`, `fb`, `fb test`, `fb clear`, `fb text <x> <y> <text>`, `fb console full\|off\|<lines>` | The screen (HDMI on the Pi 4 and 5, the firmware's framebuffer). One process, `nsk_fbdraw`, owns it; every program draws by sending it messages (`/dev/fbdraw`, `<fbdraw.h>`), so any number can draw at once. The calls are those of the QNX program's `QNX_Draw.h` (`fb_init`, `clearScreen`, `drawRect`, `drawCircle`, `drawString`, `drawGreyscaleImage`; `<QNX_Draw.h>` exists too). `nsk_fbdraw` also shows the console on the screen: it follows the system log, so the boot messages are there from the first line even though it starts late. `fb console <lines>` keeps the text to the bottom lines and leaves the rest for pictures. Meant to be started from `/sd/etc/init.sh` (`start fbdraw`), where it can be commented out. The screen must be connected when the board starts |
| `start kbd`, `start kbd se` | A USB keyboard or number pad: `devu-kbd`, a driver process, takes the first HID keyboard from `io-usb` (boot protocol, interrupt endpoint) and types what is pressed on the console, `/dev/ser1`, through `tcinject()`. Shift, Ctrl, Caps Lock, Num Lock, arrows, key repeat; US or Swedish layout (ASCII only). With `start fbdraw` the board is usable with a screen and a keyboard alone. What is typed on the console is now in the system log too (`dmesg`) |
| `start serusb`, `run gps`, `runio gps 1` | USB serial devices of the CDC ACM class (a u-blox GPS receiver, modems): `devc-serusb`, a driver process as in QNX, registers `/dev/serusb1`. A program opens it, sets the speed with `tcsetattr()`, waits with `select()` and reads, as on QNX (`<termios.h>`, `<glob.h>` for `/dev/serusb*`). Always raw; no FTDI, CP210x, PL2303 or CH340 adapters. `gps` shows the receiver's NMEA sentences; `runio gps 1` sets the clock from them once it has a fix. The Pi 5's boot script starts the driver if such a device is plugged in at boot |
| `wifi scan`, `wifi join <ssid> [passphrase]`, `wifi status`, `wifi save`, `wifi <COMMAND>` | Pi 5: Wi-Fi (CYW43455) as a second interface of `io-net`, with WPA2 by passphrase and open networks. The control interface is that of QNX SDP 8.0: `wpa_ctrl_open()`, `wpa_ctrl_request()` with `SCAN`, `ADD_NETWORK`, `SET_NETWORK`, `SELECT_NETWORK`, `STATUS`, `SAVE_CONFIG` ... under `/var/run/wpa_supplicant/wlan0`. Needs the chip's firmware in `/sd/firmware`. See [docs/WIFI.md](docs/WIFI.md) |
| `trace run <program> [arguments]`, `trace view [--from <ms>] [--ms <n>]`, `trace start\|stop\|status`, `trace live [<program>]`, `trace trigger <event> [value]`, `trace snap`, `trace list`, `trace serve` | The kernel's event trace, as QNX's System Profiler: scheduling, messages, interrupts and the kernel lock, recorded in a ring for each CPU. `trace live` draws the CPUs in a kitty terminal; a trigger freezes a snapshot around an event; `tools/nsktrace.py <board> --capture 2000 -o trace.json` on the PC writes a file for ui.perfetto.dev and prints what stands out. To turn it on: nothing is recorded until `trace run <program>` (that program and what works for it, from its start to its end, then a picture with a row for each thread), `trace start` or `trace live`; `trace stop` ends it; a PC fetches the records from `runio /proc/boot/trace serve`. `make TRACE=0` builds a kernel without it. Programs add marks of their own with QNX's `trace_logi()`, `trace_logs()` and `trace_logf()` from `<sys/trace.h>` (example: `tracemark`). See [docs/TRACE.md](docs/TRACE.md) |
| `date`, `date <yyyy-mm-dd> <hh:mm[:ss]>` | The real-time clock (UTC): show it, or set it. `CLOCK_REALTIME` counts from boot until it is set: by `date`, by `clock_settime()` from a process with I/O privilege, or at boot on the Pi 5 from the board's own clock (in its power chip, read through the firmware by the `board` server; it keeps time while the board has power or a battery on J5, and `date` writes it) and from a Witty Pi 5 HAT's clock if one is attached (`wittypi`). Without either the board runs as before, with the clock counting from boot. The C library has `gmtime_r`, `timegm`, `mktime`, `strftime`, `ctime` and `settimeofday`; there are no time zones. Files written to a FAT card carry the time |
| `/etc/init.sh`, `/sd/etc/init.sh`, `source <file>`, `start usb\|i2c\|spi\|wittypi\|serusb\|kbd\|fbdraw`, `ip en\|wl dhcp`, `ip en\|wl <address>[/<bits>] [<gateway>]`, `ip dns <address>` | Boot scripts: after init has started the console, network, board server, SD card and remote shells, a shell runs `/etc/init.sh` from the image, which is the board's own (`boards/<board>.init.sh` in the sources; the Pi 5's starts its USB, I2C and SPI drivers and reads a Witty Pi's clock) and then `/sd/etc/init.sh` from the card, if there is one, for what one board should do besides: a fixed address or DHCP, Wi-Fi, a USB driver, tests. One shell command a line; `#` begins a comment. The card's script is echoed to the console as it runs. `source` runs any such file. Changing an interface's address ends the connections over it |
| `gpio`, `gpio show [jtag\|uart\|i2c\|spi\|pwm\|pcm\|<GPIO>...]` | Raspberry Pi: the 40-pin header. `gpio` is a table of all 40 pins with what each is now (input, output or its alternate function, read from the GPIO registers), its pull and its level; `gpio show` draws the header as a picture in a terminal with the kitty graphics protocol, each pin in the colour of its function, and marks the pins named (`gpio show uart`, `gpio show 22 23`). Only reads. On the Pi 5 the pins only: RP1's function registers are not read yet |
| `jtag`, `jtag on`, `jtag off`, `jtag show` | the CPU's debug port for an external debugger: its state and the pins to connect. Pi 4: JTAG only (the BCM2711 has no SWD); `jtag on` puts it on GPIO 22-27 of the header at run time (ALT4, pull-ups on TRST and TMS; no `config.txt` change), `jtag off` gives the pins back. ROCK 5B: SWD on the SD slot's pins while no card is in. Pi 5: SWD, set up by the firmware from `config.txt`. `jtag show` adds a picture of the header with the pins marked (kitty) |
| `use <program>` | how to run a program of the image, from the `#ifdef __USAGE` block in its source (as in QNX); `help` ends with the list of programs in `/proc/boot`, which `run` finds by name alone (`run hello`) |
| `nc <address> <port>`, `nc -l <port>` | a TCP connection on the terminal: lines typed go out, what arrives is shown; a line with only `.` closes it |
| `relay <end> <end>` | join two TCP ends and copy both ways, like socat. An end is `L:<port>` (listen) or `<address>:<port>` (connect): `relay L:8022 192.168.1.10:22` forwards a port. Runs in the background (`slay relay` ends it) |
| `start tunnel` | start the reverse tunnel of `/sd/tunnel.conf` (also started at boot): see "SSH from anywhere" |
| `sendfile <port> <file>` | the opposite of `recv`: `nc <address> <port> > file` on the other machine fetches the file |
| `sync` | write out what the SD card server still holds for open files (closing a file does it too) |
| `led <green\|red> <on\|off>`, `reboot [tryboot]`, `shutdown [tryboot]` | Pi 4 only: the board's LEDs; reset the board (with `tryboot`: start from `tryboot.txt` once, see "Trying a new image once"); stop it so that it can be unplugged (both sync first; after `shutdown` the firmware halts until the power is cycled). `cat /dev/board` prints revision, MAC address, temperature, the clock frequency of the cores and whether the firmware is throttling them |
| `temp` | Pi 4: the SoC temperature, the cores' clock in MHz and the firmware's throttling flags (`0`: not throttled), e.g. `temperature 47.2 C, cores 1500 MHz, throttled 0` |
| `uptime` | time since boot |
| `exit` | leave a remote shell (the console shell stays) |

Echo and line editing (backspace, Ctrl-U, Ctrl-C, and the up and down arrows through the last ten lines) are done by the terminal's driver, not the shell: `user/lib/tty.c`, used by the serial driver and by telnetd. `read()` on a terminal returns one finished line.

## Threads

`ThreadCreate(pid, func, arg, attr)` takes a `struct _thread_attr` laid out like QNX's (flags, stack size, stack address, exit function, policy, `sched_param`, guard size).

- **Stack:** `__stacksize` (default 16 KiB, minimum 4 KiB) is allocated from the kernel heap with one guard page below it, or the caller passes its own in `__stackaddr`. `__guardsize` itself is ignored (the guard is always one page). For caller-supplied stacks a magic word at the stack base is checked at every kernel exit.
- **Priority and policy:** 0 means inherit from the creator.
- **Name:** `pthread_setname_np()`, or `nsk_spawn()`, which creates and names in one call.
- **TLS:** `TPIDR_EL0` points at a 16-byte TCB at the top of the stack. Compiler `__thread` variables follow it (aarch64 local-exec model; alignment up to 16), and the TCB's first word points at a QNX-style `struct _thread_local_storage`, reachable with `__tls()`. `errno` is per thread through it.

### SMP scheduling and affinity

Each CPU has a kernel stack, a pinned idle thread, a local timer and its own current thread, address space and register state. A ticket lock serializes kernel calls and interrupt handling. Outside the kernel, eligible threads execute concurrently. Each CPU picks the highest-priority eligible thread from the shared ready queues. A GIC software interrupt preempts a peer when higher-priority work becomes runnable there.

`nsk_runmask(mask)` sets the calling thread's allowed CPUs and returns its previous mask. Bit 0 selects CPU 0. For example, `nsk_runmask(4)` pins the caller to CPU 2. Passing zero reads the mask. A mask containing offline CPUs returns `-EINVAL`. New threads inherit the creator's mask and new processes start with all online CPUs enabled. `nsk_cpu()` reports the logical CPU handling that call.

## Floating point and SIMD: only for threads that use it

This is the one place NSK deliberately differs from a plain "save everything" switch.

- The kernel and ordinary threads are built with `-mgeneral-regs-only`. They cannot touch FP/SIMD registers.
- A thread owns an FP context (528 bytes: q0–q31, FPCR, FPSR) only if it was created with `NSK_THREAD_FPU` in `__flags`, or, in the default build, once it first uses FP.
- While a thread without an FP context runs, FP access is trapped (`CPACR_EL1.FPEN = 0`).
- An FP thread saves its live registers on switch-out and restores them on switch-in, including migration. A kernel call that returns to the same thread keeps its FP registers live.

Two build modes:

| build | a thread without the flag uses FP |
|---|---|
| `make` (lazy, default) | gets a context on first use and carries on. Existing QNX-style code works unchanged. |
| `make FP_STRICT=1` | is killed with a message. FP use becomes an explicit, per-thread decision. |

`ps` reports thread switches and FP context loads across the online CPUs.

Code that uses FP must be compiled without `-mgeneral-regs-only`; see the per-file rule for `apps/fptest.c` in the Makefile. Note that compilers also use SIMD registers for things like struct copies and `va_list`, so "this thread does no maths" is not enough: the code has to be built for general registers only.

What it costs, measured with `run /proc/boot/fpbench` on a Raspberry Pi 4 (two runs):

| Measurement | Result |
|---|---|
| Message round trip between two threads of a process, neither using FP | 0.94 to 0.97 µs |
| The same once the threads use FP | 1.06 to 1.08 µs, about 0.12 µs more |
| A new thread's first FP instruction (the trap that creates its state) | 1.0 µs |
| `a*x + y` on single-precision floats, scalar | about 250 million per second |
| The same with NEON, four at a time | about 1,500 million per second |

A thread that has used FP keeps its state for good, so "once the threads use FP" is the steady state of any program that does arithmetic on floats.

## Sizes and speed

Measured on the Raspberry Pi 4 build (`BOARD=rpi4`), idle after boot with 9 processes and 24 threads:

| What | Size |
|---|---|
| Kernel source (`src/`) | 4,311 lines (3,559 before SMP; the other figures in this table are from that build) |
| Kernel code, with the self tests and the image filesystem server that are linked into it | 68 KiB |
| Kernel static data | 276 KiB, of which 128 KiB is the system log |
| Kernel heap, reserved / in use | 4 MiB / 85 KiB |
| One thread's kernel structure | about 600 bytes (96 slots) |
| Image filesystem: 17 programs and three small files | 1.03 MiB |
| The file on the SD card (kernel + filesystem) | 1.11 MiB |
| Smallest program (`hello`) | 45 KiB, nearly all of it C library: programs are linked statically and without discarding unused functions |
| Largest program (`io-net`, with lwIP) | 144 KiB |
| RAM reserved by the kernel image, data and heap | 5.4 MiB |
| RAM in use by all processes | 3 MiB, of the pool NSK hands out (58 MiB when this was measured; about 890 MiB since 0.14) |

So the whole running system, network stack and SSH server included, occupies under 9 MiB of the board's memory.

| Operation on the Pi 4 | Time |
|---|---|
| Message round trip, two kernel threads | 0.76 µs |
| Message round trip, two threads of one process | 0.95 µs |
| Message round trip, a process to a server in another address space (`bench` in the shell) | 2.5 µs |
| Sending a 594 kB image to the board and writing it to the SD card | 2 s |

The step from 0.95 to 2.5 µs is the address space switch: without address-space identifiers the translation cache is flushed each time.

## Address spaces and processes

The kernel lives in the upper half of the address space and each process gets its own lower half.

| Where | What | Who may touch it |
|---|---|---|
| Upper half (`0xFFFFFF80_00000000` + physical address) | kernel text (read + execute), rodata and IFS (read only), data, heap and the first GiB of RAM (read + write, never executable), UART and GIC | EL1 only |
| Lower half, per process | the program's code, constants, data and a 64 KiB stack | that process, at EL0 |
| Lower half, kernel threads | nothing mapped, so address 0 always faults | - |

- **Processes:** `nsk_run(path, arg0, arg1)`, or `run <file>` in the shell, loads a static ELF64 program from the IFS into a new address space and starts it at EL0. When it exits or faults, all its pages are returned.
- **Threads in a process:** `ThreadCreate` from EL0 adds a thread to the caller's process. The kernel provides the stack (64 KiB by default, `__stacksize` up to 960 KiB, or the caller's own via `__stackaddr`) with unmapped space below it, and builds the thread's TLS at the top: a copy of the program's `PT_TLS` image for `__thread` variables, and the block that holds `errno`. `ThreadJoin` waits for a thread and collects its return value, whether it is still running or already ended.
- **Exit:** `ThreadDestroy(-1, ...)`, which is what `exit()` and returning from `main` do, ends every thread of the process. As in QNX, a fault in any thread ends the whole process.
- **Kernel calls from EL0:** the same `svc` interface as kernel threads use. Every pointer a process passes is checked against its own page tables first.
- **Messages across address spaces:** `MsgSend`, `MsgReceive` and `MsgReply` copy between the two sides through the kernel's own mapping of physical memory, so neither address space has to be the current one.
- **Output from a process:** `printf` → `write()` → an `_IO_WRITE` message (shaped like QNX's, in `include/iomsg.h`) to the serial driver, which is itself a process. Ordinary processes cannot reach the UART.
- **Drivers are processes:** a process started with I/O privilege can map device registers (`mmap_device_memory`) and receive interrupts as pulses (`InterruptAttachEvent`). `user/devc-ser.c` is the PL011 driver; it registers `/dev/ser1`.
- **Path manager:** a server names its channel with `nsk_path_attach()`; the longest matching name wins. `open()` finds the server and sends it the path (`_IO_CONNECT`); the descriptor it returns is, as in QNX, a connection id. `read`, `write`, `close`, `opendir` and `readdir` work on it.
- **Files:** the image filesystem is a server registered as `/` (`apps/ifs_server.c`), so `open("/etc/motd")` works from any program.
- **The shell is a process** (`user/sh.c`) on whatever terminal it was started on; programs it runs inherit that terminal.
- **Network:** `io-net` holds lwIP (and on the Pi 4 the GENET driver) and gives programs BSD sockets by message, see [docs/SOCKETS.md](docs/SOCKETS.md). Without Ethernet there is still 127.0.0.1. `telnetd`, an ordinary program, is the remote shell on TCP port 23.
- **Clean-up:** when a process ends, its channels are destroyed (clients blocked on them get `ESRCH`), its names and interrupts are released, its memory is returned, and every server it had a connection to gets a `_PULSE_CODE_DISCONNECT` pulse so it can free what it kept for that connection (open files, sockets).
- **Faults:** a process that touches kernel memory, or anything not mapped for it, is killed and the kernel carries on. A fault inside the kernel itself prints `KERNEL FAULT` and halts.
- **Kernel threads:** run in EL1t on their own stack, each with an unmapped guard page below it. The kernel proper runs in EL1h on each CPU’s kernel stack; register state is saved into the thread structure.

### Programs and their C library

`user/` holds the EL0 programs, packed into `/proc/boot` of the IFS by `make`:

| program | what it shows |
|---|---|
| `hello` | `printf` from EL0, pid and thread id |
| `hello_tracemark` | times three 64 KiB reads from a USB disk (`/usb`, else the SD card) and a 1 ms sleep with user events (`trace run hello_tracemark`, then `trace list`) |
| `tracemark` | user events in the kernel trace with QNX's `<sys/trace.h>` calls (`trace run tracemark`, then `trace list`) |
| `threads` | three threads with their own stacks, `__thread` variables and `errno`, a shared atomic counter, `pthread_join` return values |
| `crash` | one thread reads kernel memory; the whole process is killed |
| `sh` | the shell: one on the serial port, one per TCP terminal connection |
| `io-net` | the network process: lwIP and an Ethernet driver, GENET on the Pi 4 or the GEM in RP1 on the Pi 5; loopback only elsewhere |
| `probe` | reads one device register and reports if it survived: how init finds out whether the Pi 5's RP1 is reachable |
| `utest` | unit tests at EL0: see Tests below |
| `devc-ser` | the serial driver (started at boot with I/O privilege) |
| `sshd` | the remote shell over SSH, port 22: see "SSH" |
| `fpbench` | measures what floating point and SIMD cost: message round trips with and without FP threads, the first-use trap, scalar and NEON arithmetic. It was the first program built to use FP (now also `mathtest`, `net_run` and the other programs of `user/nn`, the C++ programs and those with the RKNN runtime). Its source is written to build for QNX Neutrino too (`qcc -o fpbench user/fpbench.c`), for a comparison on the same board; that build has not been tried |
| `relay` | joins two TCP ends (the shell's `relay`); with `/sd/tunnel.conf`, the board's end of the reverse tunnel for SSH |
| `pdebug` | a gdb server for one process, over TCP (started by the shell's `debug`) |
| `dumper` | writes `/sd/core/<name>.core` when a process faults, and logs to `/sd/log` (Pi 4) |
| `board` | Pi 4: the LEDs, the firmware mailbox and the watchdog, as `/dev/board` (privileged) |
| `devb-sdmmc` | Pi 4: the SD card and its FAT filesystem, as `/sd` (privileged; FatFs + our SDHCI driver) |
| `diskbench` | writes one big file to `/usb` (or `/sd`), reads it back, checks it and reports MB/s: `runio diskbench [<MiB> [1]]`, default 100 MiB |
| `devb-umass` | a USB disk and its FAT filesystem, as `/usb` (the same file server over USB mass storage, through `io-usb`; `start usb` on the Pi 4 starts both, see [docs/BSP-RPI4.md](docs/BSP-RPI4.md)) |
| `devtest` | exercises the driver calls, then exits holding a name, a channel and an interrupt |
| `mathtest` | the math library: 566 checks of `<math.h>`, `strtod` and `printf("%f")`. See "C++ and the math library" |
| `cxxtest` | C++17 with libc++: constructors, `new`, `thread_local`, containers, `std::thread`. Only in the image when libc++ has been fetched |
| `rknn_load [--lib <dir>] [--model <file.rknn>] [--input <file>] [--run]` | loads Rockchip's closed RKNN runtime (`librknnrt.so`, a Linux library for the RK3588's NPU) from files into itself and calls it; with `devrknpu` running it runs the model on the NPU (`runio rknn_load ...`). The runtime is not part of NSK. See [docs/RKNN.md](docs/RKNN.md) |
| `runio rknn_demo [<model.rknn> [<picture>]]`, `rknn_demo_cxx` | examples of inference with the RKNN API in a C and a C++ program of one's own (built when `tools/get-rknn.sh` has fetched Rockchip's header); see "In a program of your own" in [docs/RKNN.md](docs/RKNN.md) |
| `runio santa_rknn [--cores <n>] [--frames <n>] [--show <n>] [--text]` | `santa` with its pose model on the NPU through the RKNN runtime (`/sd/rknn/posenet.rknn`): 14 ms for the model where `santa` takes 609 ms; draws at most `--show` pictures a second (default 4); needs `devrknpu`. See [docs/RKNN.md](docs/RKNN.md) |
| `runio devrknpu` | the NPU's driver for the RKNN runtime (ROCK 5B), serves `/dev/rknpu`; takes the place of `devrocket` (`slay devrocket` first, `runio devrocket` to go back) |
| `kitty` | draws a 320x240 test pattern in the terminal with the kitty graphics protocol (kitty, Ghostty, WezTerm, Konsole). Instant under QEMU; about half a minute at 115200 baud |

`user/lib` is a small C library, and `user/include` its headers, so programs are ordinary C with `int main(void)`:

- `<stdio.h>`: `printf`, `vprintf`, `snprintf`, `vsnprintf`, `puts`, `putchar`. Conversions `%d %i %u %x %X %o %p %s %c %%` with `-`, `0`, width, `*`, `.precision` for strings, and `l`, `ll`, `z`. Floating point (`%f %e %g %a`) only in programs built with the math library, see below. One `printf` is one message, at most 255 characters, so lines from different threads do not interleave.
- `<pthread.h>`, `<semaphore.h>`: `pthread_create`, `pthread_join`, `pthread_exit`, `pthread_self`, on top of `ThreadCreate`, `ThreadJoin` and `ThreadDestroy`, plus the mutex, condition variable and semaphore calls. `pthread_attr_t` is `struct _thread_attr`, as in QNX.
- `<unistd.h>`, `<fcntl.h>`, `<dirent.h>`, `<sys/mman.h>`, `<stdlib.h>`, `<string.h>`, `<errno.h>`: `open` (with `O_CREAT`, `O_TRUNC`, `O_APPEND`, `O_EXCL` where the server can write), `read`, `write`, `close`, `unlink`, `rename`, `opendir`, `readdir`, `mmap_device_memory`, `nsk_dma_alloc`, `getpid`, `usleep`, `exit`, `strtol`, the usual memory and string routines, per-thread `errno`. Descriptors 0, 1 and 2 are the terminal the program was started on.
- `malloc`, `calloc`, `realloc`, `free` (`user/lib/malloc.c`): first fit in 64 KiB arenas from `mmap(MAP_ANON)`, one mutex, 16-byte alignment; requests of 128 KiB and more get their own mapping and go back to the kernel on `free`. A double free or a corrupted block stops the program with a message. `mmap` supports anonymous memory only and allocates its pages at once.

**Your own program, without rebuilding the system.** Programs do not have to be in the image: the shell also runs them from the SD card.

```sh
# 1. write it:  user/myprog.c  (an example with this name is in the tree)
# 2. build just that program
make BOARD=rpi4 build/rpi4/user/myprog
# 3. send it to the running board's SD card
tools/netupdate.py 192.168.1.135 build/rpi4/user/myprog --name myprog --no-reboot
# 4. on the board
nsk# run /sd/myprog            # or: run /sd/myprog 7 9   (two numbers, in __nsk_arg[0] and [1])
```

`runio /sd/myprog` gives it I/O privilege (a driver), `debug /sd/myprog` starts it under the gdb server; give gdb the same file, `build/rpi4/user/myprog`, which carries the debug information. Compiler flags are `USER_CFLAGS` in the Makefile, for all programs; for one program add a line like the one `fpbench` has, for example `$(O)/user/myprog: USER_CFLAGS += -O3`, or, to use floating point, the `filter-out -mgeneral-regs-only` form of that line. A program is one C file here; one made of several files needs its own rule, as `io-net` has, and an entry in `tools/usage.py` for its usage text. That text is a block in the source, as in QNX:

```c
#ifdef __USAGE
%C - what it does

%C [arguments]
#endif
```

The build stores it in a `.usage` section of the program file, and the shell's `use myprog` prints it with `%C` replaced by the name.

To put a program into the image instead, so that it is in `/proc/boot` at every boot, add its name to `USER_PROGS` in the Makefile. Programs are built with `-mgeneral-regs-only`, like the kernel; a thread that needs floating point asks for it with `NSK_THREAD_FPU` in its attributes (or just uses it, in the default lazy build), and its source file must then be compiled without that option.

### C++ and the math library

**Math.** `<math.h>` and `<fenv.h>` are there, with `libm.a`: the `double` and `float` functions of C99, from musl 1.2.5 (MIT, in `third_party/musl-math`). No `long double`. A C program that wants it is listed in `FP_PROGS` in `cxx.mk`; it is then built with FP registers allowed and also gets `printf("%f")` and `strtod`. Other programs are unchanged. `run mathtest` checks it.

**C++.** Programs can be C++17: `user/myprog.cpp`, built with clang++ and LLVM's libc++ 18.1.8. Global constructors, `new`, `thread_local`, the containers, strings, smart pointers and `std::thread` with its mutexes and condition variables work. Exceptions, RTTI, iostream, filesystem and locales are off: what would throw calls `abort()`. libc++'s sources are fetched, not kept here:

```sh
make BOARD=virt WITH_CXX=1     # once: fetches libc++ into build/libcxx-18.1.8 and builds it
nsk# run cxxtest
```

[docs/CXX.md](docs/CXX.md) has the checklist of what works and what is next, how to build your own program, how the runtime pieces work, and sizes.

**Linux shared libraries.** A program can also load aarch64 Linux shared objects from files and call them: `user/solib` is a loader with the part of glibc such a library expects, made for Rockchip's RKNN runtime (`rknn_load`). See [docs/RKNN.md](docs/RKNN.md).

### Synchronisation objects

Mutexes, condition variables and semaphores, QNX style (`include/sync.h`, usable from kernel threads and from programs):

- The object (`sync_t`) lives in the program's memory. The kernel only keeps the queue of waiting threads, keyed by process and address.
- **Mutex:** locking and unlocking an uncontended mutex is one atomic compare-and-swap, with no kernel call. `SyncMutexLock` is called only to wait, `SyncMutexUnlock` only when someone is waiting. The mutex is handed straight to the highest-priority waiter.
- **Priority inheritance:** while threads wait for a mutex, its owner runs at the highest waiter's priority. A self test sets up the classic inversion (low holds, high waits, medium hogs) and checks that low is raised.
- **Condition variable:** `SyncCondvarWait` releases the mutex and waits in one step; a signalled thread gets the mutex back before it returns.
- **Semaphore:** `SyncSemWait`, `SyncSemPost`.
- POSIX names on top: `pthread_mutex_lock/trylock/unlock`, `pthread_cond_wait/signal/broadcast`, `sem_init/wait/post`.

- With a time limit: `pthread_mutex_timedlock`, `pthread_cond_timedwait`, `sem_timedwait`, over `TimerTimeout` (see "Timers").

### Timers

QNX's timer calls, and the POSIX ones on top of them.

| Kernel call | POSIX | What it does |
|---|---|---|
| `TimerCreate` | `timer_create` | A timer on `CLOCK_REALTIME` or `CLOCK_MONOTONIC` that delivers a pulse (or nothing: `SIGEV_NONE`) |
| `TimerSettime` | `timer_settime` | Set it: at an absolute time (`TIMER_ABSTIME`) or after a relative one, once or then every interval; 0 stops it |
| `TimerInfo` | `timer_gettime`, `timer_getoverrun` | Time left, interval, state, overruns |
| `TimerDestroy` | `timer_delete` | |
| `TimerAlarm` | `alarm` | The process's alarm. There are no signals, so when it expires the process ends, which is `SIGALRM`'s default action |
| `TimerTimeout` | `pthread_mutex_timedlock`, `pthread_cond_timedwait`, `sem_timedwait` | A time limit on the next kernel call, if it blocks in one of the named states (send, reply, receive, sleep, join, mutex, condvar, semaphore): it returns `ETIMEDOUT` |

- The tick is 1 ms. A timer never fires early; an interval is at least one tick.
- As in QNX there are two queues: monotonic (every relative timer, and absolute ones on `CLOCK_MONOTONIC`) and time of day (absolute on `CLOCK_REALTIME`; setting the clock moves these). A tick delivers at most 50 events: up to 25 monotonic, then time of day with what the budget still holds, then monotonic again with the rest. What is left waits for the next tick.
- An overrun is an expiry that gave no pulse of its own: whole periods that went by, or a full pulse queue (32) on the channel.
- `TimerTimeout` is armed inside the kernel together with the blocking, so there is no gap between "start the timeout" and "block" in which the time could run out unnoticed. It holds for one kernel call, whether that blocks or not. Reading the clock is a kernel call too: read it before, not between.
- When a send times out waiting for its reply, the server's later `MsgReply` gets `ESRCH`. A receive id now carries the number of the send as well as the thread, so that such a late reply cannot answer the thread's next send.
- A process's timers go when it ends. There are 64 in the system.

Not yet: recursive mutexes, `SyncDestroy`, robust mutexes (if the owner dies, waiters stay blocked until the process ends), inheritance through a chain of mutexes.

### How much of POSIX

Counting the functions of POSIX.1-2017 (about 1,190 in its System Interfaces volume), the C library has **151, about 13 %**. They are the ones a small program reaches for first:

| Area | Functions | Notes |
|---|---|---|
| strings and characters | 42 | `<string.h>`, `<strings.h>`, `<ctype.h>` (ASCII), `strtol` and relatives |
| `<stdio.h>` | 33 | `printf` family without floating point; `FILE` streams with `fopen`, `fgets`, `fread`, `fwrite`, `fseek`, `fprintf` |
| files | 19 | `open`, `read`, `write`, `close`, `lseek`, `stat`, `fstat`, `unlink`, `rename`, `mkdir`, `opendir`, `fsync`, `mmap` (anonymous only) |
| threads | 19 | `pthread_create`/`join`, mutexes, condition variables, semaphores, `sched_yield` |
| `<stdlib.h>` | 17 | `malloc` family, `qsort`, `bsearch`, `rand`, `exit`, `abort` |
| sockets | 16 | TCP and UDP over IPv4: `socket`, `bind`, `listen`, `accept`, `connect`, `send`, `recv`, ... |
| time | 5 | `clock_gettime`, `nanosleep`, `sleep`, `time`, `clock` |

Some of these are thinner than their names: there is no real-time clock, so `time()` counts from boot; `getenv()` always returns NULL; `access()` only tests existence.

**An outside check.** `make BOARD=rpi4 LIBCTEST=1` fetches musl's [libc-test](https://wiki.musl-libc.org/libc-test.html) suite (MIT licence; it is not kept in this repository) and builds 13 of its tests into one program, `run /proc/boot/libctest`: strings, `strtol` and relatives, `qsort`, `clock_gettime`, thread-local storage, `malloc(0)`. All 13 pass, under QEMU and on a real Pi 4. The first run failed one: the suite found that the `strtol` family did not detect overflow, mishandled `0xz` and accepted impossible bases, which our own tests had not asked about. The suite's other tests need parts of POSIX that are not here (floating-point formatting, `scanf`, signals, `fork`, locales). The official POSIX conformance suite (VSX-PCTS, from The Open Group) and the Open POSIX Test Suite in the Linux Test Project assume a shell, `fork` and signals on the target, so they cannot run here yet.

What is missing is mostly what does not exist underneath, not library work: processes as POSIX knows them (`fork`, `exec`, `wait`, a program's arguments and environment), signals, pipes, `select` and `poll`, `dup`, users and permissions, terminal control (`termios`), locales and wide characters, floating-point formatting and `<math.h>`, dynamic linking. A program that needs those needs kernel work first.

### The ELF loader

`src/proc.c`, about a hundred lines of our own: static, non-PIE ELF64 aarch64 executables; each `PT_LOAD` segment is copied into fresh pages with the segment's permissions. Open-source loaders exist (for example `jserv/min-dl`, BSD-2, and `johannst/elfload`, MIT), but they are built to run inside a Linux process and map files with `mmap`; none fits a kernel filling page tables from an in-memory image, and a static loader is small. Not supported: dynamic linking, PIE, and mapping read-only segments straight from the IFS (execute in place).

### What is still open

- An ended thread keeps its kernel slot until it is joined or the process exits, unless it was created detached. There are 96 thread slots in total.
- No ASIDs and a TLB flush per address-space switch make messages between processes slow under QEMU (tens of microseconds).
- Connection ids are global, not per process. Any process can therefore send on any connection. (`MsgReply` is only accepted from the process that owns the channel.)

### Debugging note

The kernel starts with the MMU off at its physical address and is linked high, so gdb must use hardware breakpoints (`hbreak`), as `gdbinit` does.

## Tests

A multicore boot prints `init: 48 tests, all passed (0 failures)`. A single-core boot runs 47 tests. Without libc++ (see "C++ and the math library") `cxxtest` is skipped and both numbers are one lower. The additional multicore test checks remote preemption with the target CPU's timer masked.

| Where | What | Count |
|---|---|---|
| `apps/init.c` | system tests: messages, pulses, round robin, preemption, stacks, TLS, FP switching, IFS, memory protection, processes, isolation, loader, page leaks, driver clean-up (with DMA memory), the EL0 serial driver, the network process, sockets (twice, the second run proves clean-up), message priority inheritance, SMP at EL0 and remote preemption | 25 on SMP |
| `apps/unit.c` | unit tests as kernel threads: formatting, strings, allocators, IFS lookups, 14 error returns, `MsgError` and truncation, send-queue order, sender info, files by message, thread info, pulse queue, FIFO vs RR, yield, `SchedSet`/`SchedGet`, clock and sleep, join, mutex, mutex errors, priority inheritance, condition variable, semaphore | 21 |
| `user/utest.c` | unit tests at EL0, 136 checks: printf formats, libc and descriptors, files and directories, malloc and mmap (also from three threads), 26 calls the kernel must refuse (bad pointers, privileged calls), thread attributes, an EL0 message server, sync objects between threads | 1 (136) |
| `user/smptest.c` | pinned FIFO workers on every CPU, forced FP/TLS migration, remote stop, register inspection, resume and process teardown | 1 |
| `user/mathtest.c` | the math library against a table of known values, `strtod`, `printf("%f")`: 566 checks | 1 (566) |
| `user/cxxtest.cpp` | C++17: one line per feature, 116 checks | 1 (116) |
| `user/nettest.c` | sockets over loopback, 41 checks: TCP with `read`/`write`, 100 kB through an 11 kB window, a refused connection, UDP with `sendto`/`recvfrom`, and the remote shell in line mode and in Telnet mode | 2 (41) |

`run /proc/boot/utest` repeats the EL0 set from the shell. To add a test, see the comment at the top of `apps/unit.c` or `user/utest.c`. Timing checks are loose because QEMU adds jitter.

## Device drivers

Drivers are EL0 processes, written the Neutrino way. See [docs/DRIVERS.md](docs/DRIVERS.md) for the model, a step-by-step guide with a skeleton, and what is still missing. `ps` in the shell lists the registered names and who owns them.

The kernel keeps only a polled output routine on the UART, for `kprintf` (what QNX calls the debug callout). Because the kernel and the driver both write to the same UART, a kernel message can land in the middle of a program's line.

## Image filesystem (IFS)

NSK reads an image filesystem in the QNX IFS on-disk layout: an `imagefs` header, a list of directory entries (files, directories, symbolic links), the file data, and a checksum trailer.

- `tools/mkifs.py -o out.ifs dir` packs a directory tree. `tools/mkifs.py -l image` lists one and checks its checksum. It is our own tool, written from the published format description; it contains no QNX code.
- `make` packs the `ifs/` directory and links the image into the kernel. `make IFS=path/to/image.ifs` links a different image instead, for example one made by QNX's `mkifs`.
- Supported: plain, uncompressed, little-endian images without a startup header (what QNX calls a non-bootable or secondary IFS). Not supported: compressed images and the newer signed trailers.
- **Not yet checked against QNX's own tools.** Please run `dumpifs build/rpi5/nsk.ifs` from your SDP. If it lists the same seven entries as `mkifs.py -l`, the layout is right.
- The publicly available `dumpifs` clones on GitHub are copies of QNX's source under QNX's licence, not open source, so none is bundled here.
- The reader is in the kernel (`src/ifs.c`), as in QNX, where procnto serves the boot image. ELF programs in the image can be run as processes.

## Layout

```
boards/{virt,virt3,rpi4,rpi5,rock5b,beagley}.h  UART/GIC addresses, IRQ numbers, load offsets (the only board-specific code)
src/boot.S                 arm64 Image header; EL3/EL2 -> EL1; primary and secondary entry, stacks and MMU
src/vectors.S              exception entry: save frame into the thread, switch to the kernel stack
src/mmu.c                  kernel and per-process page tables, guard pages, page pool
src/proc.c                 processes and their threads, ELF loader, copying between address spaces
user/                      EL0 programs; user/lib and user/include: their C library
include/iomsg.h            the write() message shared by programs and the console server
src/smp.c                  CPU discovery, spin-table/PSCI release and secondary startup
src/main.c                 "startup": console, GIC, timer, then the kernel
src/kernel.c               threads, scheduler, messages, pulses, interrupt events, kernel calls
src/fpu.S                  FP/SIMD save and restore
src/kmalloc.c              kernel heap (4 MiB after the image): stacks, FP contexts
src/ifs.c, src/ifs_blob.S  read-only image filesystem, and the image itself
tools/mkifs.py             host tool: build and list IFS images
ifs/                       the files that go into the default image
src/{uart,gic,timer}.c     PL011, GICv2/GIC-400 and GICv3, ARM generic timer
src/trace.c                the event trace (docs/TRACE.md); tools/nsktrace.py reads it on the PC
include/neutrino.h         kernel-call API (ThreadCreate, MsgSend, ...), svc #0 with number in x8
apps/init.c                system tests, echo server, console server (kernel threads)
apps/unit.c                unit tests
include/sync.h             mutex, condition variable, semaphore
docs/DRIVERS.md            how to write a driver
user/devc-ser.c            the serial driver process
apps/ifs_server.c          the image filesystem as a message server, registered as /
user/sh.c                  the shell
user/net/                  io-net: GENET (Pi 4) and GEM/RP1 (Pi 5) drivers, RP1 interrupts (rp1.c), lwIP glue, sockets
user/lib/socket.c          the socket calls, as messages (include/sockmsg.h)
user/lib/tty.c             terminal line discipline: echo and editing
user/telnetd.c             the remote shell
user/ssh/                  sshd: the SSH protocol, SHA-256, ChaCha20, terminals for its sessions
third_party/tweetnacl/     TweetNaCl 20140427 (public domain), unchanged
user/pdebug.c              gdb server for one process (TCP)
user/dumper.c              core files on the SD card
user/board.c               Pi 4: LEDs, firmware mailbox, reboot (/dev/board)
user/fs/                   devb-sdmmc: SDHCI driver, FAT file server for /sd
                           devb-umass: the same file server over a USB disk (umass.c), /usb
third_party/fatfs/         FatFs R0.15a (ChaN, BSD-style licence), unchanged; our ffconf.h is in user/fs
tools/tunnel-server.py     the public end of the reverse tunnel: run it on a machine anyone can reach
tools/netupdate.py         host tool: send a new image to a running board, reboot it (`--tryboot`: boot it once)
tools/tftpd.py             host tool: read-only TFTP server, for U-Boot on the ROCK 5B to load nsk.bin from
docs/BSP-BEAGLEY.md        BeagleY-AI: what is supported, booting from U-Boot, the QEMU machine
docs/TRACE.md              the event trace: `trace live`, snapshots around a trigger, files for Perfetto
docs/NN.md                 TensorFlow Lite models without TensorFlow Lite: user/nn and the net_run command
docs/RKNN.md               Rockchip's RKNN runtime (librknnrt.so) loaded into an NSK program, and devrknpu, the NPU driver for it
user/solib/                a loader for Linux shared libraries, the glibc they expect, the RKNN API for programs (rknn.mk)
user/devrocket.c           ROCK 5B: the NPU's driver for user/nn (/dev/rocket)
user/devrknpu.c            ROCK 5B: the NPU's driver for the RKNN runtime (/dev/rknpu)
user/nn/                   reader and operations for .tflite models; user/nn/rocket: their NPU side
docs/CXX.md                C++17 programs and the math library (cxx.mk; third_party/musl-math)
docs/UBOOT-ROCK5B.md       ROCK 5B: U-Boot in SPI flash, and a boot order that starts NSK by itself
tools/ext4test.c           host test of the ext2/3/4 reader: `cc -o ext4test tools/ext4test.c`, then `ext4test image.img dir [auto]` compares an image made by `mke2fs -d dir` with `dir`
tools/mksd.sh              host tool: an SD card image for QEMU
docs/SOCKETS.md            sockets: what works, how it works
third_party/lwip/          lwIP 2.2.1 (BSD licence), unchanged
docs/BSP-RPI4.md           Raspberry Pi 4 board support and networking
apps/fptest.c              the only file allowed to use FP registers
sdcard/rpi{4,5}/config.txt for booting on real boards; `make BOARD=... sdcard` collects the rest
```

## How it maps to QNX

| QNX Neutrino | NSK now |
|---|---|
| 256 priorities, FIFO/RR, preempted thread to the head of its queue | same |
| `ThreadCreate` with `_thread_attr` | same call; stack size/address, policy, priority, exit function honoured |
| TLS block per thread, `errno` through it | same idea; layout written from memory, check against SDP headers |
| `MsgSend` / `MsgReceive` / `MsgReply`, SEND/RECEIVE/REPLY-blocked states | same, single-part messages (no IOVs yet) |
| server runs at the client's priority | same (also for pulses) |
| pulses, `_pulse` layout, rcvid 0 | same |
| `sync_t`, `SyncMutexLock`, `SyncCondvarWait`, `SyncSemWait`, priority inheritance | same idea and names; recursive mutexes too |
| `TimerCreate`, `TimerSettime`, `TimerInfo`, `TimerDestroy`, `TimerAlarm`, `TimerTimeout`; the monotonic and time-of-day queues, 50 events a tick | same calls; pulse events only, the alarm ends the process (no signals), 1 ms tick, no tolerance or high-resolution timers |
| `InterruptAttachEvent` + `InterruptUnmask` | same, pulse events only, from privileged processes too |
| drivers as processes, `mmap_device_memory`, names under `/dev` | same shape: `devc-ser` at EL0, `/dev/ser1` |
| FP context per thread | per thread, but opt-in or on first use; see above |
| IFS served by procnto, `/proc/boot` | read-only IFS in the kernel; programs run from `/proc/boot` |
| startup-* builds the syspage, then procnto | `kmain` does both, no syspage yet |
| processes at EL0, one address space each | yes, with threads; built-in services are still kernel threads |
| `open`/`read`/`write` as messages to a resource manager | `_IO_CONNECT`, `_IO_READ`, `_IO_WRITE`, `_IO_DEVCTL` and `_IO_CLOSE` to the server behind the name |
| process manager reached by messages (`spawn`) | a kernel call, `nsk_run` |
| procnto path manager, resource managers | a path manager in the kernel (`nsk_path_attach()`, longest prefix); servers answer the `_IO_` messages themselves, there is no resource manager library |

## Design notes

- **Context switch:** every exception saves a 272-byte frame (x0–x30, SP_EL0, ELR, SPSR) into the current thread's structure. The C handler returns the frame to resume, which may belong to another thread. `TPIDR_EL0` is swapped in C on the way out, and FP state as described above.
- **Kernel calls:** `svc #0` with the number in x8 and arguments in x0–x4. The result is returned in x0. A blocking call leaves its x0 to be written by whoever unblocks the thread, for example `MsgReply`.
- **Time:** a 1 ms tick from CNTP. The tick count comes from the counter, not from counting interrupts, so a late interrupt never makes sleepers late.
- **Boot:** the image carries an arm64 Linux Image header. QEMU and the Pi firmware therefore load it with the Linux protocol: the DTB arrives in x0, and the GIC is handed to the non-secure world. Starting at EL3 (`raspi5b,secure=on`) also works.
- **Secondary cores:** Pi 4 reads the spin-table release addresses from the device tree. With the armstub and no DTB it uses `0xe0`, `0xe8` and `0xf0`. QEMU `virt` and Pi 5 use the PSCI conduit and CPU affinities supplied by the device tree. Direct EL3 boot without a PSCI provider runs on the boot CPU.

## Next steps, roughly in order

1. Per-process connection tables and channel ownership checks; ASIDs.
2. Multi-part messages (`MsgSendv`, IOVs).
3. Exercise SMP under sustained load on physical boards.
4. Parse the device tree for device addresses instead of the tables in `boards/*.h`.
5. A way for a server to share DMA memory with a client, and DMA memory taken back when a process ends (today a driver's client allocates it itself and needs I/O privilege: `devrocket`, `devrknpu`).
6. picolibc or musl on top of these kernel calls (the math library already is musl's).
