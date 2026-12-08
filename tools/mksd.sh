#!/bin/sh
# Make an SD card image for QEMU: one FAT32 partition holding the top-level
# files of build/$BOARD/sdcard (run "make BOARD=rpi4 sdcard" first).
#   tools/mksd.sh sd.img [size, default 64M]    then  SD=sd.img ./run.sh rpi4
#   BOARD=rpi5 tools/mksd.sh sd.img             then  SD=sd.img ./run.sh rpi5
# Needs only a host C compiler: the image is made with FatFs (tools/fatimg.c).
# QEMU wants the size to be a power of two.
set -e
IMG=${1:?usage: tools/mksd.sh sd.img [size]}
SIZE=${2:-64M}
SRC=build/${BOARD:-rpi4}/sdcard
[ -d "$SRC" ] || { echo "no $SRC: run make BOARD=${BOARD:-rpi4} sdcard"; exit 1; }
mkdir -p build/host
sed 's/\(#define[[:space:]]*FF_USE_MKFS[[:space:]]*\)0/\11/' user/fs/ffconf.h > build/host/ffconf.h
${HOSTCC:-cc} -O1 -w -Ibuild/host -Ithird_party/fatfs -o build/host/fatimg \
    tools/fatimg.c third_party/fatfs/ff.c third_party/fatfs/ffunicode.c
rm -f "$IMG"
truncate -s "$SIZE" "$IMG"
ARGS=""
for f in "$SRC"/*; do
  [ -f "$f" ] && ARGS="$ARGS $f /$(basename "$f")"
done
build/host/fatimg mkfs "$IMG" $ARGS
build/host/fatimg ls "$IMG"
