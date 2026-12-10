# /etc/init.sh of the Raspberry Pi 4: run at boot by a shell, after init has
# started the console, the network, the board server, the SD card and the remote shells.
# One shell command a line; # begins a comment.
#
# This file is part of the image (boards/rpi4.init.sh in the sources): the
# board's defaults. What only your board should do goes into
# /sd/etc/init.sh on the card, which is run after this one.
#
# Examples for the card's file:
#
#   ip en 192.168.1.50/24 192.168.1.1    # a fixed Ethernet address and its router
#   ip dns 192.168.1.1
#   ip en dhcp                           # back to DHCP (as from the start)
#   start fbdraw                         # the screen (HDMI): console text, and drawing for programs
#   run utest                            # tests
#   run nettest
#   led green off
#   start tunnel                         # SSH from anywhere: see /sd/tunnel.conf in the README

# Nothing more to start on this board by default.
