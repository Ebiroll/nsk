# /etc/init.sh of the BeagleY-AI: run at boot by a shell, after init has
# started the console, the network (loopback only) and the remote shells.
# One shell command a line; # begins a comment.
#
# This file is part of the image (boards/beagley.init.sh in the sources):
# the board's defaults.
#
# Only the basic peripherals are started at boot on this board: the serial
# console (main_uart0 on the debug header), the interrupt controller, the
# timers and the four CPUs. Below is what the board has besides, with the
# address and interrupt of each (from the QNX BSP for the J722S and Linux's
# device trees). None of these lines has been tried on the board: take the
# "#" away from one at a time. Interrupt numbers are GIC numbers (SPI + 32).

# The SD card slot (MMC1): an SDHCI at 0x0fa00000, interrupt 115. The Pi's
# SDHCI driver may need changes for TI's controller (its clock is 200 MHz).
#runio /proc/boot/devb-sdmmc 0x0fa00000 200000000

# USB. The USB-C socket is a DesignWare controller whose xHCI registers are
# at 0x31000000 (interrupt 220). The four USB-A sockets sit behind a hub on
# the Cadence controller, xHCI registers at 0x31210000 (interrupt 258).
# U-Boot must have run "usb start" for the ports to have power.
#runio /proc/boot/devusb 0x31000000
#runio /proc/boot/devusb 0x31210000

# Ethernet is TI's CPSW3G switch at 0x08000000: there is no driver for it
# yet, so the network is loopback only (telnet 127.0.0.1 works).

# I2C (the 40-pin header's bus is main_i2c1 at 0x20010000, interrupt 194)
# and SPI need drivers for TI's controllers: not written yet.

# The two C7x DSP cores as accelerators (Thames): devthames asks TI's system
# firmware for the cores, loads /lib/firmware/j722s-c71_0-fw and _1-fw (put
# into the image with "make BOARD=beagley THAMES_FW=<directory>"), starts
# them and waits for their handshake. Then: cat /dev/thames
# Arguments: which cores (1, 2, or 0 for both), then 1 to load anew a core
# that is running already.
#runio /proc/boot/devthames

# Tests:
#run utest
#run nettest
