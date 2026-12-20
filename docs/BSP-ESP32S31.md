# ESP32-S31 on ESP-Mosaico

NSK boots directly from the S31 mask ROM on both HP cores in [Espressif esp-emu 1.6.0](https://github.com/espressif/esp-emulator/releases/tag/v1.6.0) and [esp32sim 0.4.0](https://github.com/mikroverk/esp32sim/releases/tag/v0.4.0). Physical ESP-Mosaico testing is pending.

## Build and run

Use Clang with RV32 support, LLD, llvm-size and esptool 5.7.0. Put the emulator binaries on PATH or in `build/s31-tools`. For a fresh checkout with both emulator releases extracted and on PATH, run

```sh
python3 -m venv build/s31-tools/env
build/s31-tools/env/bin/python -m pip install esptool==5.7.0
# Only esp32sim needs the separate ROM file.
"$(dirname "$(command -v esp32sim)")/tools/fetch-rom-elfs.sh" build/s31-tools
make BOARD=esp32s31
make BOARD=esp32s31 test-both
make BOARD=esp32s31 run
```

The interactive target connects esp-emu to UART0. At `nsk>`, enter `help` for the command list. Use Ctrl-C to exit. NSK keeps the ROM's UART0 pin and baud configuration and uses interrupt-driven receive and polled transmit. It has no USB serial driver.

| Make target | Coverage |
| --- | --- |
| `test-esp-emu` | Normal firmware in Espressif's emulator with 16 MiB PSRAM by default. Override with `PSRAM_MB=32` for example. |
| `test-sizes` | Espressif emulator with 0, 4, 8, 16, 32 and 64 MiB in sequence. |
| `test` | esp32sim's Mosaico model with a separate simulator image. Defaults to the interpreter. Set `SIM_FLAGS=` to allow JIT. |
| `test-run` | Programs: threads, a fault, kill, and memory given back. |
| `test-debug` | The gdb server on UART1, driven by a real gdb. Needs a host `gdb` that knows RISC-V. |
| `test-both` | Both emulator tests, including UART0 command injection and response checks, with `test-keys`, `test-run` and `test-debug`. |
| `report` | Run esp-emu, report heap availability and calculate the raw NOR space above the image for profiles with a known capacity. |
| `test-ai` | Run the [optional TFLite Micro digit classifier](../ai-tools/README.md) on esp-emu after `ai-tools/setup.sh`. |
| `test-media` | Microphone in both emulators, both camera sensors in esp-emu, and the errors without codec or camera module. |
| `test-speech` | Run [micro_speech](../ai-tools/README.md#micro_speech) on recorded words through the microphone driver in esp-emu. |
| `test-wifi` | [Wi-Fi](#wi-fi) in esp-emu after `wifi-tools/setup.sh`: WPA3, WPA2 and open networks, wrong passphrases, and files from a web server on the host. |
| `test-panel` | Exercise esp32sim's virtual Wi-Fi and the Mosaico display in esp32sim. Save the captured frame in `build/esp32s31/panel.png`. |
| `test-sd` | Build the SD host profile, write a file on a fresh 64 MiB FAT32 card, check the FSInfo free count and filesystem, then reboot read-only and read the file. Requires dosfstools. |

Set `ESPTOOL`, `ESP_EMU`, `ESP32SIM` and `ROM` to override the executables and the path to `esp32s31_rev0_rom.elf`. Logs are in `build/esp32s31/esp-emu.log` and `build/esp32s31/test.log`. Use `make BOARD=esp32s31 clean` to remove only this board's output.

## Shell and board profiles

The build packs `ifs/` using `tools/mkifs.py`. Supply `IFS=path/to/image.ifs` to embed a different image. At boot, the `io-ifs` thread registers the root and device paths. It handles NSK connect, read, write and close messages. The shell reads UART0 via `/dev/ser1`. The up and down arrows recall the last eight commands. IFS files are read-only and the shell lists directories directly from the image. Shell commands are built into the kernel image. [Programs](#programs) are separate files.

```text
ls /
cat /etc/issue
ls /dev
write /dev/ser1 hello
write /dev/null discarded
accel
free
threads
uptime
```

On Mosaico, `mic` and `camera` also work. See [microphone and camera](#microphone-and-camera).

All profiles provide `/dev/ser1`, `/dev/null` and `/dev/zero`. Select a kit with `make BOARD=esp32s31 KIT=generic run` or add a header in `boards/s31/` with a kit name and the relevant peripherals. Each additional kit builds in `build/esp32s31-<kit>`.

- `mosaico` is the default. Use `fill 63488` for a red RGB565 frame and `write /dev/lcd NSK on Mosaico` for text on the 480 × 480 CO5300 QSPI panel. Touch input and the separate SPI NAND are unsupported.
- `generic` leaves display and SD pins alone and makes no assumption about NOR size.
- `sdhost` targets a separate fixture with a native one-bit SDMMC connection on slot 0. Mosaico has no built-in SD socket. Use `make BOARD=esp32s31 KIT=sdhost run SD_IMAGE=card.img` with a disposable FAT32 image. Try `ls /sd`, `write /sd/check.txt hello` and `cat /sd/check.txt`. Writing replaces the file. Only the shell accesses FatFs, with a fixed date of January 1, 2026 until a wall clock is available. The driver uses an internal SRAM DMA buffer. The repo's FatFs R0.15a includes the [upstream FAT32 FSInfo correction](https://elm-chan.org/fsw/ff/updates.html) at offset 508. The R0.16 directory iteration fix addresses a regression introduced in R0.15b.

In the esp32sim image, `wifi nsk-test` is something else than [Wi-Fi](#wi-fi): it joins an open virtual AP and resolves the simulator gateway at 10.0.2.2 by ARP, without the radio driver, WPA, DHCP or TCP/IP.

## Boot and memory

U-Boot is optional. The [Linux BSP](https://github.com/espressif/esp-linux-bsp) packages SPL, U-Boot, Linux and a filesystem. NSK fits in SRAM and performs its own board initialization. The [S31 SPL](https://github.com/espressif/u-boot/tree/9afa344496a6899ed655870d99b1682b16eb0c36/board/espressif/esp32s31) provides a register and timing reference. The build has no Linux or U-Boot dependency.

- `nsk.elf` contains symbols. `nsk.bin` is the esptool image for the ROM bootloader slot at 0x2000. `flash.bin` is the merged image for esp-emu.
- The entry point is 0x2f010000. The linker leaves 64 KiB at each end of HP SRAM outside NSK's region. Code, data, two 16 KiB trap stacks and the internal heap share the middle 384 KiB.
- The normal firmware configures octal PSRAM and reads the density from MR2. The memory window starts at 0x50000000. Each 64 KiB page gets its own mapping. Boot writes and verifies tags at both ends of every page to check for aliases. This samples the range and does not exhaustively test every byte. A failed density read or tag check leaves only the internal heap.
- The allocator prefers SRAM, then uses the verified PSRAM extent, except the first 1 MiB for programs and, in the Wi-Fi image, the next 2 MiB for `io-net`, for allocations including large thread stacks. The heap lock and scheduler state stay internal. Allocator metadata consumes a small part of each extent.
- **Simulator only** — esp32sim 0.4.0 supplies raw PSRAM backing on Mosaico but rejects serial mode-register transfers. `esp32sim.bin` uses `ESP32SIM_RAW_PSRAM` to skip those transfers and select the board model's 16 MiB. It still exercises the mapping, page checks and allocator. Only the Espressif emulator tests device density detection. Never flash the simulator variant.

The Mosaico profile assumes [16 MiB SPI NOR](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s31/esp-mosaico/user_guide_v1.0.html). The report subtracts the 8192-byte boot offset and the exact binary size. It ignores erase-block alignment and any factory partitions. The result is a layout estimate, not a safe write range. The shell's `free` reports currently allocatable heap bytes across both cores.

## Execution and tests

Hart 0 initializes memory and releases hart 1 through its ROM boot address. Each HP hart has a local CLIC, trap stack and pinned idle thread. Both use a shared ready queue protected by a ticket lock. SYSTIMER comparators 0 and 2 provide independent 1 kHz ticks from a 16 MHz counter. Hart 0 handles global deadlines. Matrix sources 65 and 66 deliver interprocessor interrupts for scheduling and remote CLIC updates. The low-power core stays outside the scheduler.

Driver IRQ numbers equal 32 plus the matrix source. The BSP allocates CLIC IDs 18 through 47. A driver receives a pulse, clears its device and calls InterruptUnmask. UART0 uses source 9. The boot test borrows comparator 1 and moves the receiving thread to the other hart before unmasking.

The boot checks include thread migration, 256 shared-memory exchanges, 32 cross-core message round trips, priority inheritance, preemption, TLS, joining, timer pulses, receive timeout and 64-bit realtime. With PSRAM present, a near-capacity allocation backs the shared-memory check. A separate thread migrates with a 512 KiB stack in PSRAM. After `NSK ESP32-S31 PASS`, both test runners verify the UART monitor.

The RV32IMAC build uses the ILP32 ABI with Zicsr. ECALL uses a7 for the call number, a0 through a4 for arguments and a0 for the result. Clock calls pass 64-bit values through memory. Sleep takes the low and high halves in a0 and a1. Threads run in machine mode in a shared address space. The limit is 96 threads including the idle threads and monitor. Stack sentinels detect some overflows. Protected processes and guard pages remain unported.

The [S31 datasheet, section 4.1.1.1](https://documentation.espressif.com/esp32-s31_datasheet_en.pdf#page=41) lists RV32IMAFC, Zb, Zcb, Zcmp, Zcmt, XespLoop and XespV. Espressif describes [128-bit SIMD on one application core](https://developer.espressif.com/workshops/introduction-to-esp32-s31-with-vision/overview-soc/) for quantized neural networks. NSK reserves XespV for one service. The threads of a program built for the hardware floating-point ABI (`-mabi=ilp32f`) keep their floating-point registers. The kernel and the included programs use none.

## Programs

A program is an RV32 ELF file that runs as a process. It uses the C library in `user/lib` and NSK's kernel calls. Its threads, channels, timers, interrupts and memory go when it ends.

| Command | Purpose |
| --- | --- |
| `run` | List the programs. |
| `run demo [arguments]` | Run one and wait. Ctrl-C ends it. |
| `run demo &` | Run it in the background. |
| `kill` | End the running program. |
| `debug demo [arguments]` | Start it stopped, for gdb. |
| `debug` | Stop the running program, for gdb. |

`demo` and `threads` are included. `demo crash` follows a null pointer and `demo spin` never ends. Add your own with `make BOARD=esp32s31 APPS=path/to/name.c`. The build writes `build/esp32s31/user/name.elf` with symbols for gdb and `build/esp32s31/user/name` without them, which goes to `/proc/boot`. A program can read its command line with `nsk_cmdline()`.

- **No memory protection** — a program shares the kernel's address space and privilege. A bad read or jump that traps ends only the program. A stray write to SRAM or a device can still take the whole system down.
- **One at a time** — programs are linked for a fixed address, 0x50000000, and get the first 1 MiB of PSRAM. Without PSRAM there are none. `malloc` and thread stacks use the rest of PSRAM.
- **Limits** — the main stack is 64 KiB, other stacks 16 KiB by default. There is no floating point library. Reading standard input returns at once, with 0 bytes if nothing was typed. Programs cannot start programs.

## Wi-Fi

```sh
wifi-tools/setup.sh
make BOARD=esp32s31 WIFI=1 run
```

At `nsk>`, join the emulator's access point. `get` is a small web client:

```text
wifi scan
wifi join myssid mypassword
run get example.com/
```

| Command | Purpose |
| --- | --- |
| `wifi` | State, network and address. |
| `wifi scan` | The networks in range. |
| `wifi join <name> [passphrase]` | Join with WPA2, WPA3 or, without a passphrase, an open network. Use quotes around a name with spaces. The address comes from DHCP. |
| `wifi leave` | Leave it. |
| `wifi <COMMAND>` | A command of the WPA control interface, such as `STATUS-VERBOSE` or `LEVEL DEBUG`. |

The emulator's network has the host's connection to the internet. Its gateway, 192.168.4.1, is the host's loopback: `run get 192.168.4.1:8000/` reads from `python3 -m http.server` there. Set another network with `WIFI_SSID` and `WIFI_PASSWORD` on the make command line.

- **How it works** — `io-net`, NSK's network process with lwIP, is linked with Espressif's driver for the S31: libraries without source, plus the WPA supplicant and Mbed TLS from ESP-IDF v6.3, unchanged. `user/wifi/esp` gives them the FreeRTOS calls they expect. The kernel reads `io-net` from flash at 0x100000 when `wifi` is first used.
- **Programs** — use the socket calls of `user/lib`: `socket`, `connect`, `bind`, `accept`, `select`, `getaddrinfo` and so on. `user/rv32/get.c` is an example.
- **Memory** — 2 MiB of PSRAM and the 128 KiB of SRAM that the kernel leaves free. Wi-Fi needs PSRAM. `WIFI=1` builds in `build/esp32s31-wifi` and raises the CPU to 320 MHz. It does not fit together with `AI_DEMO=1`.
- **Not there yet** — the network is not remembered after a reset. There is no access point mode, WPA Enterprise, Bluetooth or power saving. If `io-net` ends with an error, only a reset starts it again.
- **On the board** — untested. The emulator models the radio at the level of frames, so it says nothing about calibration, range or clocks. Flash the whole `build/esp32s31-wifi/flash.bin`, and read [the warning below](#before-testing-a-board) first.

`wifi-tools/setup.sh` fetches pinned commits from Espressif's GitHub repositories into `build/wifi`. They keep their own licenses, and nothing of them is in this repository except the settings in `wifi-tools/sdkconfig.h`.

## Debugging with gdb

The gdb server has a serial port of its own, UART1 at 115200 baud, so the console stays usable. In the emulator, UART1 is a TCP port:

```sh
make BOARD=esp32s31 run DEBUG_PORT=5556
```

In a second terminal:

```sh
gdb build/esp32s31/user/demo.elf -ex 'target extended-remote 127.0.0.1:5556'
(gdb) remote put build/esp32s31/user/demo demo
(gdb) break square
(gdb) run
```

`remote put` sends a program over the debug port. It stays in PSRAM until reset and takes precedence over an included one of the same name, so a changed program needs no new firmware. `run` starts the program that was sent or run last. Choose another with `set remote exec-file threads`. A program started with `debug demo` on the console is already there after `target extended-remote`.

Breakpoints, steps, registers, memory, variables, backtraces, threads and Ctrl-C work. A fault stops the program where it happens. `detach` lets it continue. Single steps are temporary breakpoints. There are no hardware watchpoints, so enter `set can-use-hw-watchpoints 0` before `watch`, which then steps through the program slowly. The server debugs programs, not the kernel. For that, esp-emu has `--gdb PORT`.

On the board, use a 3.3 V USB serial adapter at the right module slot's header. These are the only connections needed beside the console's:

| Header pin | Signal | Adapter |
| --- | --- | --- |
| 6 | GPIO11, UART1 TX | RX |
| 8 | GPIO10, UART1 RX | TX |
| 20 | Ground | GND |

Then `target extended-remote /dev/ttyUSB0` after `set serial baud 115200`. An interaction module in that slot uses the same pins for its keys, so remove it. Other pins can be chosen in `boards/s31/mosaico.h`. Neither this wiring nor running code from PSRAM has been tested on hardware. esp32sim has no UART1, so that build runs programs but has no debug port.

## AI and DSP acceleration

Run `accel` at the shell to repeat the arithmetic checks. The normal image prints `CPU1 XespV INT8 dense and INT16 DSP OK`. The esp32sim 0.4.0 interpreter traps on `esp.zero.xacc`, so its separate image explicitly selects scalar arithmetic. The normal image requires S31 XespV hardware or Espressif's emulator.

The `accel` worker owns PIE state and, in the optional AI build, the hardware loop registers. It runs only on [HP CPU1](https://github.com/espressif/esp-idf/blob/master/components/riscv/vectors.S) and receives synchronous NSK messages from threads on either hart. It can be preempted because no other code, including interrupt handlers, uses PIE registers. Keep direct PIE instructions confined to this worker. The assembly in `src/rv32/xespv.S` uses [Espressif's XespV 2.2 instruction encodings](https://github.com/espressif/binutils-gdb/blob/esp-binutils-2_45/include/opcode/riscv-opc.h) so the normal Clang build still works.

Include `s31_accel.h` from an S31 thread after boot. All three functions return zero on success or a negative error. Inputs and outputs are shared pointers. Keep them valid until the call returns, avoid overlapping outputs and leave IPC timeouts disarmed.

| API | Computation |
| --- | --- |
| `s31_dot_i8` | Signed INT8 dot product, 16 samples per vector |
| `s31_dot_i16` | Signed INT16 dot product, 8 samples per vector |
| `s31_dense_i8` | Signed INT8 matrix times vector in a single request, with a byte stride between weight rows |

Use 16-byte aligned inputs and pad weight rows to a multiple of 16 bytes for vector loads. Other naturally aligned inputs and trailing elements use scalar arithmetic. The worker combines partial sums in 64 bits before the signed 40-bit accumulator can overflow. Results are raw sums. The caller handles bias, scaling and activation.

Boot checks both cores as clients and places one client's data in PSRAM when available. `make BOARD=esp32s31 test-both` exercises both backends, including negative values, a padded dense layer, a scalar tail and a sum exceeding 40 bits. Emulator results establish functional behavior only. Measure performance on the physical board, especially for short requests where IPC may dominate.

## Microphone and camera

| Command | Result |
| --- | --- |
| `mic [seconds]` | Record and print sample count, time, peak, RMS, mean and overruns |
| `camera [frames]` | Capture frames, show the middle 480 columns on the LCD and print the sensor and brightness range |

`/dev/mic` and `/dev/camera` are served by the `io-mic` and `io-cam` threads. Each has one client at a time, and a second open returns `-EBUSY`. The hardware is set up on the first open.

- **Microphone** — `/dev/mic` gives 16 kHz mono signed 16-bit samples. The ES8311 is an I2S target on I2S0 with a 4.096 MHz MCLK. AHB DMA fills a ring of sixteen 20 ms blocks in SRAM. A read returns at most the rest of one block and waits for new audio. A reader that falls 300 ms behind continues with the newest block and the overrun is counted. The speaker amplifier stays off.
- **Camera** — each open of `/dev/camera` captures a new 640 × 480 UYVY frame of 614,400 bytes, then reads return it in order. The driver probes for the OV3640 (module V1.2) and the SC101IOT (V1.4) and loads [Espressif's register table](../third_party/esp-cam-sensor/README.nsk.md). AXI DMA writes the frame to PSRAM, so the camera needs PSRAM. The module belongs in the left slot. Its D2 line shares a pad with USB Serial/JTAG, which is disconnected when the camera is first opened.

Pins are in `boards/s31/mosaico.h` and follow CoreBoard V1.2. The drivers refuse a board whose eFuse says V1.0, because its codec pins differ. The [Linux BSP](https://github.com/espressif/esp-linux-bsp) contains image packaging only. The drivers follow ESP-IDF, [esp-mosaico-bsp](https://github.com/esp-mosaico/esp-mosaico-bsp), esp_codec_dev and esp-video-components.

`make -j4 BOARD=esp32s31 test-media` plays a 1 kHz tone and a brightness ramp. In esp-emu the codec and sensors are only register files, so the tests confirm chip IDs, DMA and data layout, not register settings. esp32sim models the ES8311 but not the camera module. Microphone gain, exposure, colours and pixel clock timing need a real board.

## Run in a browser

Nothing is uploaded by either page. Neither has been tried with NSK yet.

- [Espressif's player](https://espressif.github.io/esp-emulator/): choose ESP32-S31, drop `build/esp32s31/flash.bin` on the Firmware box and press Run. Type in the UART0 console. The page has no codec, camera or LCD, so `mic` and `camera` report that no device was found. For [Wi-Fi](#wi-fi), use `build/esp32s31-wifi/flash.bin`. The page has an access point of its own, by default `myssid` with `mypassword`. According to [its guide](https://github.com/espressif/esp-emulator/blob/main/docs/guides/BROWSER.md), joining and DHCP work at once, and anything beyond needs the relay program offered in its Network panel. Its [Mosaico page](https://espressif.github.io/esp-emulator/mosaico/) runs Espressif's own firmware and documents no way to load another.
- [esp32sim](https://mikroverk.github.io/esp32sim/run.html): choose the `mosaico` board and select `build/esp32s31/esp32sim.bin` as both bootloader.bin and app.bin, then press Boot. The page insists on an app, but NSK runs from the bootloader slot and ignores it. Use the Terminal (UART0) tab. It shows the LCD behind a round mask, which hides the corners and most of the first text line. The real 2.16-inch panel is [square](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s31/esp-mosaico/user_guide_v1.0.html). Build the file with `make BOARD=esp32s31 build/esp32s31/esp32sim.bin`.

## Optional inference


The [INT8 image test](../ai-tools/README.md) uses `AI_DEMO=1` and the `digits` command. The `speech` command listens for yes and no. They add TensorFlow Lite Micro and ESP-NN to a separate image in `build/esp32s31-ai/`. All models and inputs stay outside the IFS.

This image and the Wi-Fi image raise the CPU from the ROM's 40 MHz to 320 MHz, with the register sequence of Espressif's S31 SPL. They stay at 40 MHz if the PLL does not calibrate. The boot log shows the result.

## Before testing a board

Writing this image at 0x2000 would replace the factory bootloader and can overlap an existing partition table. Preserve the factory firmware and check flash security and layout first. Consult the [ESP-Mosaico guide](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s31/esp-mosaico/index.html) for the actual CoreBoard revision and debug wiring. Verify UART0 routing, power hold, watchdog behavior, core startup and PSRAM timing on hardware. The emulators cannot establish electrical or timing margins.
