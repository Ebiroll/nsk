#!/usr/bin/env python3
"""Wrap a U-Boot script (plain text) in a legacy uImage header, like
`mkimage -A arm64 -O linux -T script -C none -n NAME -d script.txt out.scr`.

    tools/mkscr.py sdcard/rock5b/boot.cmd boot.scr
    tools/mkscr.py --check boot.scr          # parse and verify an existing one

Format (U-Boot include/image.h): a 64-byte big-endian header (magic 0x27051956,
header CRC, time, data size, load, entry, data CRC, os, arch, type, comp, name[32]),
then the data: for a script, a table of sizes (one 32-bit entry, the script's size,
then a 0) followed by the script text.
"""
import struct, sys, time, zlib

MAGIC = 0x27051956
OS_LINUX, ARCH_ARM64, TYPE_SCRIPT, COMP_NONE = 5, 22, 6, 0

def make(text: bytes, name: str) -> bytes:
    data = struct.pack(">II", len(text), 0) + text
    dcrc = zlib.crc32(data) & 0xffffffff
    def header(hcrc):
        return struct.pack(">IIIIIII4B32s", MAGIC, hcrc, int(time.time()), len(data), 0, 0, dcrc,
                           OS_LINUX, ARCH_ARM64, TYPE_SCRIPT, COMP_NONE, name.encode()[:31])
    hcrc = zlib.crc32(header(0)) & 0xffffffff
    return header(hcrc) + data

def check(img: bytes) -> str:
    magic, hcrc, _t, size, _l, _e, dcrc, os_, arch, typ, comp, name = struct.unpack(">IIIIIII4B32s", img[:64])
    assert magic == MAGIC, "bad magic"
    zeroed = img[:4] + b"\0\0\0\0" + img[8:64]
    assert zlib.crc32(zeroed) & 0xffffffff == hcrc, "bad header CRC"
    data = img[64:64 + size]
    assert len(data) == size and zlib.crc32(data) & 0xffffffff == dcrc, "bad data CRC"
    n, term = struct.unpack(">II", data[:8])
    assert term == 0 and n == size - 8, "bad size table"
    return "OK: type %d, arch %d, name %r, %d bytes of script" % (typ, arch, name.rstrip(b"\0").decode(), n)

if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--check":
        print(check(open(sys.argv[2], "rb").read()))
    elif len(sys.argv) == 3:
        text = open(sys.argv[1], "rb").read()
        open(sys.argv[2], "wb").write(make(text, "NSK boot"))
        print(check(open(sys.argv[2], "rb").read()))
    else:
        sys.exit(__doc__)
