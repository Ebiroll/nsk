#!/usr/bin/env python3
"""Stand-in firmware files for testing devthames in QEMU's beagley-ai machine.

    tools/thames-standin-fw.py <directory>

Writes j722s-c71_0-fw and j722s-c71_1-fw: well-formed ELF files with one
small segment in each core's memory and a 2 MiB-aligned entry point. They
hold no program: QEMU's machine plays the firmware's part itself once the
core is switched on. On a real board they do nothing; the real files are
built from https://gitlab.freedesktop.org/tomeu/thames-firmware/.
"""
import os, struct, sys

def standin(path, address):
    body = b"NSK stand-in for the Thames C7x firmware\0".ljust(64, b"\0")
    ehdr = struct.pack("<16sHHIQQQIHHHHHH", b"\x7fELF\x02\x01\x01" + bytes(9), 2, 0x9c, 1,
                       address, 64, 0, 0, 64, 56, 1, 0, 0, 0)
    phdr = struct.pack("<IIQQQQQQ", 1, 5, 0x1000, address, address, len(body), 0x1000, 0x1000)
    with open(path, "wb") as f:
        f.write((ehdr + phdr).ljust(0x1000, b"\0") + body)

if len(sys.argv) != 2:
    sys.exit(__doc__)
os.makedirs(sys.argv[1], exist_ok=True)
standin(os.path.join(sys.argv[1], "j722s-c71_0-fw"), 0xa3200000)
standin(os.path.join(sys.argv[1], "j722s-c71_1-fw"), 0xa4200000)
