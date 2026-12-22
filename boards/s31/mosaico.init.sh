# /etc/init.sh of the ESP-Mosaico kit: run as the system starts, after the
# network of /etc/wifi.conf is joined and before the first prompt.
# One console command a line; # begins a comment.
#
# This file is part of the image (boards/s31/mosaico.init.sh in the sources).
#
# Examples:
#
#   debug -t tcp                         # gdb over Wi-Fi, port 2345
#   fill 63488                           # the screen all red (RGB565)
#   run demo                             # a program of the image

# The screen: a greeting, and a line under it.
line 24 48 455 48
write /dev/lcd Hello from NSK
