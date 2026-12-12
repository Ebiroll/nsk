# /etc/init.sh of the ROCK 5B: run at boot by a shell, after init has
# started the console, the network, the SD card and the remote shells.
# One shell command a line; # begins a comment.
#
# This file is part of the image (boards/rock5b.init.sh in the sources): the
# board's defaults. What only your board should do goes into
# /sd/etc/init.sh on the card, which is run after this one.
#
# Examples for the card's file:
#
#   ip en 192.168.1.50/24 192.168.1.1    # a fixed Ethernet address and its router
#   ip dns 192.168.1.1
#   ip en dhcp                           # back to DHCP (as from the start)
#   run utest                            # tests
#   run nettest

# The board server: /dev/board ("cat /dev/board", "clock").
runio /proc/boot/rkboard

# The NPU: devrocket is its driver and serves /dev/rocket ("cat /dev/rocket"
# shows its state, "net_run --use_npu" runs a model on it; "use devrocket").
runio /proc/boot/devrocket

# The USB camera on the USB 2 port (EHCI at 0xfc880000): its pictures on TCP
# port 5151, for "detect" and tools/uvcview.py. Ends at once without a camera.
runio /proc/boot/devusb 0xfc880000 6

# The event trace for a PC: tools/nsktrace.py <board> --capture 2000 -o trace.json
# ("use trace"). Ends at once on a kernel built with TRACE=0.
runio /proc/boot/trace serve
