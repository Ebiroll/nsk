# /etc/init.sh of the QEMU virt machine with GICv3: run at boot by a shell, after init has
# started the console, the network and the remote shells.
# One shell command a line; # begins a comment.
#
# This file is part of the image (boards/virt3.init.sh in the sources): the
# board's defaults. What only your board should do goes into
# /sd/etc/init.sh on the card, which is run after this one.
# (QEMU has no card: only this file is run.)

# Nothing more to start on this machine by default.
