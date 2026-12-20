#!/bin/sh
# Fetch what WIFI=1 needs outside of the repository into build/: the parts of
# ESP-IDF that are used, Espressif's Wi-Fi libraries, and their toolchain.
# Everything is pinned by commit or checksum.
set -eu
cd "$(dirname "$0")/.."
root=$PWD
ai-tools/setup.sh --toolchain-only

idf=build/wifi/esp-idf
test ! -e "$idf" || { echo "$idf is there already. Remove it to fetch it again."; exit 0; }
mkdir -p build/wifi
tmp=$(mktemp -d build/wifi/download.XXXXXX)
trap 'rm -rf "$root/$tmp"' EXIT

# get <directory> <repository> <commit> <directories in it>...
get() {
    dir=$1 url=https://github.com/espressif/$2 rev=$3
    shift 3
    git init -q "$dir"
    git -C "$dir" remote add origin "$url"
    git -C "$dir" sparse-checkout set "$@"
    git -C "$dir" fetch -q --depth 1 --filter=blob:none origin "$rev"
    git -C "$dir" -c advice.detachedHead=false checkout -q FETCH_HEAD
}

c=$tmp/esp-idf/components
# ESP-IDF v6.3
get "$tmp/esp-idf" esp-idf d56cde364e78001559e8c413416f38018627432e \
    $(sed 's|^|components/|' wifi-tools/components.txt)
get "$c/esp_wifi/lib" esp32-wifi-lib 5ac149878db2f1306790587d2a4a60e6fede218e esp32s31
get "$c/esp_phy/lib" esp-phy-lib cecd9b993c353e8c14f8f48f28a9e8aa9ab6ae83 esp32s31
get "$c/esp_coex/lib" esp-coex-lib 5c9ffdeae3c0ec601c59cf740c950ab558dfe1ab esp32s31
get "$c/mbedtls/mbedtls" mbedtls 7a40aa86cb66a1cfff0bddd22b9cce5378c69ffc include \
    tf-psa-crypto/core tf-psa-crypto/dispatch tf-psa-crypto/drivers/builtin tf-psa-crypto/extras \
    tf-psa-crypto/include tf-psa-crypto/platform tf-psa-crypto/utilities
mv "$tmp/esp-idf" "$idf"
echo "Ready: make BOARD=esp32s31 WIFI=1 run"
