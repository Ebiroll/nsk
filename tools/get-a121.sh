#!/bin/sh
# Unpack Acconeer's A121 SDK for aarch64 into build/a121, for a121.mk.
# The SDK is not part of NSK and must not be put into its repository: the
# libraries are Acconeer's, under their licence, from
#   https://developer.acconeer.com  (A121 > XE121: "ACCONEER RPI XE121 A121",
#   version 1.14.0 or later: the first one built for aarch64)
# after a login and their licence terms. Download the zip there, then:
#   tools/get-a121.sh <acconeer_rpi_xe121_a121-v1_14_0.zip, or where it was unpacked> [directory]
# Needs unzip and readelf.
set -e
SRC=$1
DIR=${2:-build/a121}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
if [ -d "$SRC" ]; then                      # unpacked already
    top=$SRC
elif [ -f "$SRC" ]; then
    unzip -q "$SRC" -d "$tmp"
    top=$tmp
else
    echo "usage: tools/get-a121.sh <the SDK's zip, or the directory it was unpacked to> [directory]"
    exit 1
fi
lib=$(find "$top" -name libacconeer_a121.a | head -1)
[ -n "$lib" ] || { echo "$SRC: no libacconeer_a121.a in it"; exit 1; }
machine=$(readelf -h "$lib" 2>/dev/null | sed -n 's/^ *Machine: *//p' | sort -u | head -1)
case "$machine" in
*AArch64*) ;;
*)  echo "$SRC: its library is for \"$machine\", not AArch64."
    echo "NSK needs the aarch64 build: the RPi XE121 SDK, 1.14.0 or later."
    exit 1 ;;
esac
root=$(dirname "$(dirname "$lib")")
rm -rf "$DIR"
mkdir -p "$DIR"
for d in lib include source LICENSES; do
    [ -d "$root/$d" ] && cp -r "$root/$d" "$DIR/"
done
[ -f "$root/VERSION" ] && cp "$root/VERSION" "$DIR/"
find "$DIR" -name '*:Zone.Identifier' -delete      # what Windows adds to downloads
echo "A121 SDK $(cat "$DIR/VERSION" 2>/dev/null) in $DIR:"
ls "$DIR/lib"
echo "Names the RSS and detector libraries need from outside:"
libs="$DIR/lib/libacconeer_a121.a $DIR/lib/libacc_detector_distance_a121.a $DIR/lib/libacc_detector_presence_a121.a"
nm --defined-only $libs 2>/dev/null | awk 'NF==3{print $3}' | sort -u > "$tmp/defined"
nm -u $libs 2>/dev/null | awk '$1=="U"{print $2}' | sort -u | comm -23 - "$tmp/defined" | tr '\n' ' '
echo
