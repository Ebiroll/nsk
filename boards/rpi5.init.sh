# /etc/init.sh of the Raspberry Pi 5: run at boot by a shell, after init has
# started the console, the network, the board server, the SD card and the remote shells.
# One shell command a line; # begins a comment.
#
# This file is part of the image (boards/rpi5.init.sh in the sources): the
# board's defaults. What only your board should do goes into
# /sd/etc/init.sh on the card, which is run after this one.
#
# Examples for the card's file:
#
#   ip en 192.168.1.50/24 192.168.1.1    # a fixed Ethernet address and its router
#   ip dns 192.168.1.1
#   ip en dhcp                           # back to DHCP (as from the start)
#   start fbdraw                         # the screen (HDMI): console text, and drawing for programs
#   start kbd                            # a USB keyboard types on the console (start kbd se: Swedish)
#   run utest                            # tests
#   run nettest
#   wifi off                             # no Wi-Fi
#   wifi join "My network" "passphrase"  # or keep networks in /sd/wpa_supplicant.conf
#   usb camera                           # the video driver for a UVC camera
#   i2c speed 400000
#   runio gps 2                          # the time of day from a GPS receiver, if it has a fix

# The drivers for what is in the RP1 chip and on the 40-pin header.
start usb        # io-usb for both controllers: /dev/io-usb0, /dev/io-usb1
start i2c        # i2c-rp1: /dev/i2c1, pins 3 and 5
start spi        # spi-rp1: /dev/io-spi/spi0/dev0 and dev1, from spi.conf
start serusb     # devc-serusb: /dev/serusb1, if a USB serial device (a GPS receiver) is plugged in
start wittypi    # the time of day from a Witty Pi 5 HAT, if one is attached
