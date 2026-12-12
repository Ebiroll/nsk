#!/bin/sh
# Fetch the sources of LLVM's C++ library for NSK's C++ support (cxx.mk,
# docs/CXX.md): libc++ and libc++abi of one fixed release, checked against
# their SHA-256 sums. Only the headers and sources are unpacked (no tests,
# benchmarks or documentation): about 12 MiB, too much to keep in this tree.
# Run by "make WITH_CXX=1"; safe to run again.
#
#   libc++, libc++abi   github.com/llvm/llvm-project   Apache-2.0 WITH LLVM-exception
#
#   tools/get-libcxx.sh [directory]        (default: build/libcxx-18.1.8)
#
# The version is that of the clang this was developed with (18.1.x). The
# library has to match the compiler's major version.
set -e
VER=18.1.8
D=${1:-build/libcxx-$VER}
URL=https://github.com/llvm/llvm-project/releases/download/llvmorg-$VER
SUM_libcxx=bdecf90be0072bc720fd5c9c8ab061cdb197edd0c8ad3e170dc3e6bfaa49f388
SUM_libcxxabi=256c30d724eeb72713bc08ae1692f53aaf4ebe8a1d662c92bf59e69d6c53dce9

[ -f "$D/.fetched" ] && [ "$(cat "$D/.fetched")" = "$VER" ] && exit 0
mkdir -p "$D"

# get <name> <sha256>: download, check, unpack include/ and src/
get() {
  f=$1-$VER.src.tar.xz
  echo "  GET $f"
  curl -fsSL -o "$D/$f.part" "$URL/$f"
  sum=$(sha256sum "$D/$f.part" | cut -d' ' -f1)
  if [ "$sum" != "$2" ]; then
    echo "$f: SHA-256 is $sum, expected $2" >&2
    rm -f "$D/$f.part"
    exit 1
  fi
  rm -rf "$D/$1"
  mkdir -p "$D/$1"
  tar -xJf "$D/$f.part" -C "$D/$1" --strip-components=1 --no-same-owner \
      "$1-$VER.src/include" "$1-$VER.src/src" "$1-$VER.src/LICENSE.TXT" $3
  rm -f "$D/$f.part"
}

get libcxx    $SUM_libcxx "libcxx-$VER.src/vendor/llvm/default_assertion_handler.in"
get libcxxabi $SUM_libcxxabi
echo "$VER" > "$D/.fetched"
