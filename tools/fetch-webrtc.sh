#!/bin/sh
# Fetch the sources of the WebRTC program (user/webrtc) into build/webrtc,
# each at a fixed version, and apply our patches (user/webrtc/patches).
# Run by "make WEBRTC=1"; safe to run again.
#
#   libpeer   github.com/sepfy/libpeer            MIT
#   mbedTLS   github.com/Mbed-TLS/mbedtls         Apache-2.0 (3.6 LTS)
#   libsrtp   github.com/cisco/libsrtp            BSD-3-Clause
#   cJSON     github.com/DaveGamble/cJSON         MIT
#   coreMQTT  github.com/FreeRTOS/coreMQTT        MIT
#   minih264  github.com/lieff/minih264           CC0 (an H.264 encoder)
#   termlib   www.masswerk.at/termlib             free, with conditions (the
#             viewer page's terminal; not part of the program): keep its
#             readme.txt and samples with it, and a visible link to
#             masswerk.at/termlib in the page, which viewer.html has
#
# The versions are the ones libpeer's own submodules name (minih264 is not
# one of them), except mbedTLS:
# libpeer pins 4.1, and still supports 3.6, whose release can be compiled
# without generating any files first.
set -e
D=${1:-build/webrtc}
mkdir -p "$D"

# git_at <dir> <url> <commit>: a shallow clone of one commit
git_at() {
  if [ "$(git -C "$D/$1" rev-parse HEAD 2>/dev/null)" = "$3" ]; then return; fi
  echo "  GET $1"
  rm -rf "$D/$1"
  git init -q "$D/$1"
  git -C "$D/$1" fetch -q --depth 1 "$2" "$3"
  git -C "$D/$1" -c advice.detachedHead=false checkout -q FETCH_HEAD
}

git_at libpeer  https://github.com/sepfy/libpeer.git       5b849de378545c31d34759a145413846953e1366
git_at libsrtp  https://github.com/cisco/libsrtp.git       90d05bf8980d16e4ac3f16c19b77e296c4bc207b
git_at cJSON    https://github.com/DaveGamble/cJSON.git    203a0dec6ff06e3842fa23a1bc9825aecf56b381
git_at coreMQTT https://github.com/FreeRTOS/coreMQTT.git   03290fe0274e1c9cee5f3608e197daedbfdd1e1f
git_at minih264 https://github.com/lieff/minih264.git      fb3fa2faf21d588b39ab68999a919940abe301a5

# Our changes to the fetched sources: user/webrtc/patches/<name>-*.patch,
# applied to a clean tree each time this runs.
P=$(cd "$(dirname "$0")/.." && pwd)/user/webrtc/patches
for dir in libpeer libsrtp cJSON coreMQTT minih264; do
  set -- "$P/$dir"-*.patch
  [ -f "$1" ] || continue
  git -C "$D/$dir" checkout -q -- .
  for p in "$@"; do
    echo "  PATCH $dir: $(basename "$p")"
    git -C "$D/$dir" apply "$p"
  done
done

MBED=mbedtls-3.6.8
MBED_SHA=bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
if [ ! -f "$D/mbedtls/.ok-$MBED" ]; then
  echo "  GET $MBED"
  rm -rf "$D/mbedtls" "$D/$MBED.tar.bz2"
  curl -sSfL -o "$D/$MBED.tar.bz2" \
    "https://github.com/Mbed-TLS/mbedtls/releases/download/$MBED/$MBED.tar.bz2"
  echo "$MBED_SHA  $D/$MBED.tar.bz2" | sha256sum -c --quiet
  mkdir "$D/mbedtls"
  tar -xjf "$D/$MBED.tar.bz2" -C "$D/mbedtls" --strip-components 1
  rm "$D/$MBED.tar.bz2"
  touch "$D/mbedtls/.ok-$MBED"
fi

# termlib.js 1.66, unpacked whole (the library with its readme and samples,
# as its licence asks) into $D/termlib; the Makefile copies it beside the
# viewer page.
TERMLIB_SHA=0d6af840cb4380f503a3be7bb1014c9f9e4cf2aa6729341d71b7d1fe9eae8833
if [ ! -f "$D/termlib/.ok-1.66" ]; then
  echo "  GET termlib"
  rm -rf "$D/termlib" "$D/termlib.zip"
  curl -sSfL -o "$D/termlib.zip" https://www.masswerk.at/termlib/termlib.zip
  echo "$TERMLIB_SHA  $D/termlib.zip" | sha256sum -c --quiet
  mkdir "$D/termlib"
  unzip -q "$D/termlib.zip" 'termlib/*' -x '*/.DS_Store' -d "$D/termlib.tmp"
  mv "$D/termlib.tmp/termlib"/* "$D/termlib/"
  rm -rf "$D/termlib.tmp" "$D/termlib.zip"
  touch "$D/termlib/.ok-1.66"
fi
