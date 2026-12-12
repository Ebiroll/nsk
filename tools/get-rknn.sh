#!/bin/sh
# Fetch what rknn_load loads: Rockchip's RKNN runtime and the two GNU
# libraries it needs, as built for aarch64 Linux. They are not part of NSK
# and must not be put into its repository (see docs/RKNN.md on the RKNN SDK
# licence). Each download is checked against a SHA-256.
#   tools/get-rknn.sh [directory]        (default: build/rknn)
# Needs curl, ar, tar with xz, sha256sum.
set -e
DIR=${1:-build/rknn}

# RKNN SDK 2.5.0 (tag v2.5.0 of github.com/airockchip/rknn-toolkit2)
RKNN_REV=2c723177a94fac65cbc036d722907ddbc91980cf
RKNN_URL=https://raw.githubusercontent.com/airockchip/rknn-toolkit2/$RKNN_REV/rknpu2/runtime/Linux/librknn_api/aarch64/librknnrt.so
RKNN_SHA=4b6cc575bedf8952b13db4b1190fa3b3d2ac213f00be774ff6ccd19d651970c0
# Debian 12, arm64: GCC 12.2.0's libstdc++ and libgcc_s
DEB_URL=https://deb.debian.org/debian/pool/main/g/gcc-12
STDCXX_DEB=libstdc++6_12.2.0-14+deb12u1_arm64.deb
STDCXX_DEB_SHA=26e138c677a985775331373828a6c286c551ff397cb735d00e2383cb273d1cb2
STDCXX_SHA=532f3a12d7b8fef6cc7a064ea106b6c4ab2365674b73e743e4a385d4ffb6c8ab
GCC_DEB=libgcc-s1_12.2.0-14+deb12u1_arm64.deb
GCC_DEB_SHA=576926b283613db80168ddf76380a3bd877602778cf0d226caa7bfbfa71eacf3
GCC_SHA=046856f95f4636f1fc7c3a12bf4f3cd5634c2fc5145c3fdf7395d4f349fa69c7

check() {   # file sha256
    echo "$2  $1" | sha256sum -c --quiet - || { echo "$1: wrong SHA-256"; exit 1; }
}
have() {    # file sha256: there already, and the right one?
    [ -f "$1" ] && echo "$2  $1" | sha256sum -c --quiet - 2>/dev/null
}
# member of a Debian package: deb sha256 path-inside output sha256
from_deb() {
    if have "$4" "$5"; then return; fi
    tmp=$(mktemp -d "$DIR/deb.XXXXXX")
    echo "  GET $1"
    curl -fsSL -o "$tmp/pkg.deb" "$DEB_URL/$1"
    check "$tmp/pkg.deb" "$2"
    (cd "$tmp" && ar x pkg.deb data.tar.xz && tar -xJf data.tar.xz "./$3")
    cp "$tmp/$3" "$4"
    rm -r "$tmp"
    check "$4" "$5"
}

mkdir -p "$DIR"
if ! have "$DIR/librknnrt.so" $RKNN_SHA; then
    echo "  GET librknnrt.so (RKNN SDK 2.5.0)"
    curl -fsSL -o "$DIR/librknnrt.so.part" "$RKNN_URL"
    check "$DIR/librknnrt.so.part" $RKNN_SHA
    mv "$DIR/librknnrt.so.part" "$DIR/librknnrt.so"
fi
# the API's header, for programs of one's own (user/rknn_demo.c)
HDR_URL=https://raw.githubusercontent.com/airockchip/rknn-toolkit2/$RKNN_REV/rknpu2/runtime/Linux/librknn_api/include
mkdir -p "$DIR/include"
get_header() {  # name sha256
    if have "$DIR/include/$1" $2; then return; fi
    echo "  GET $1"
    curl -fsSL -o "$DIR/include/$1.part" "$HDR_URL/$1"
    check "$DIR/include/$1.part" $2
    mv "$DIR/include/$1.part" "$DIR/include/$1"
}
get_header rknn_api.h 2d4160cd868efd7b83a72587e411c16d6972da5876e067bd73665cea778ce666
get_header rknn_custom_op.h af5983da0ca244ca31dc3162aa683322b0285531196c7a770f29cd2e3b8ccaa6
get_header rknn_matmul_api.h aaadd9a7118de30a06b222996b6731db77095d00f5931a7a98c83a67f14a4d42
from_deb $STDCXX_DEB $STDCXX_DEB_SHA usr/lib/aarch64-linux-gnu/libstdc++.so.6.0.30 "$DIR/libstdc++.so.6" $STDCXX_SHA
from_deb $GCC_DEB $GCC_DEB_SHA lib/aarch64-linux-gnu/libgcc_s.so.1 "$DIR/libgcc_s.so.1" $GCC_SHA
echo "in $DIR:"
ls -l "$DIR"
echo "librknnrt.so is under Rockchip's RKNN SDK licence: do not add it to the NSK repository."
