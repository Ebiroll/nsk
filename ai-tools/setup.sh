#!/bin/sh
# Fetch the two build dependencies outside of the IFS. Linux x86-64.
# With --toolchain-only just the compiler (wifi-tools/setup.sh).
set -eu
cd "$(dirname "$0")/.."
mkdir -p build/ai build/s31-tools
tmp=$(mktemp -d build/ai/download.XXXXXX)
trap 'rm -rf "$tmp"' EXIT

fetch() {
    curl -fLSs --retry 2 "$1" -o "$tmp/archive"
    echo "$2  $tmp/archive" | sha256sum -c -
}

rev=131773e66a9860ae88a32bde952676af4615f338
if [ "${1:-}" != --toolchain-only ] && [ ! -d "build/ai/esp-tflite-micro-$rev" ]; then
    fetch "https://codeload.github.com/espressif/esp-tflite-micro/tar.gz/$rev" \
          e4625243d23be91f7d455cf823279c07f7139547e5e75ab24825ba5a1ae55ee1
    tar -xzf "$tmp/archive" -C "$tmp"
    mv "$tmp/esp-tflite-micro-$rev" build/ai/
fi

if [ -z "${ESP_PREFIX:-}" ] && [ ! -x build/s31-tools/riscv32-esp-elf/bin/riscv32-esp-elf-g++ ]; then
    test "$(uname -sm)" = "Linux x86_64" || {
        echo "Set ESP_PREFIX to an installed Espressif toolchain on this host." >&2
        exit 1
    }
    fetch https://github.com/espressif/crosstool-NG/releases/download/esp-16.2.0_20261109/riscv32-esp-elf-16.2.0_20261109-x86_64-linux-gnu.tar.xz \
          3d2c4207421b46e0b442ec294b4fed6ab8019f82e6d0c61d7e02b962c75cbcc0
    tar -xJf "$tmp/archive" -C "$tmp"
    mv "$tmp/riscv32-esp-elf" build/s31-tools/
fi
