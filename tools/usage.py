#!/usr/bin/env python3
"""usage.py <program> <out>: the text of the program's "#ifdef __USAGE" block,
as in QNX, written to <out> for the build to store in the program's .usage
section (the shell's "use" prints it). Writes nothing and exits 1 when the
source has no such block.

    #ifdef __USAGE
    %C - what it does

    %C [args]
    #endif

"%C" stands for the program's name; the shell fills it in.
"""
import os
import sys

# programs built from more than one file: where their main() is
SOURCES = {
    "io-net": "user/net/main.c",
    "devb-sdmmc": "user/fs/main.c",
    "sshd": "user/ssh/main.c",
    "webrtc": "user/webrtc/main.c",
    "i2c-rp1": "user/i2c/rp1.c",
    "wifi-test": "user/wifi/wifi-test.c",
    "spi-rp1": "user/spi/rp1.c",
    "spi-bcm2835": "user/spi/bcm2835.c",
}


def usage(name):
    src = SOURCES.get(name, "user/%s.c" % name)
    if not os.path.exists(src):
        return None
    lines, inside = [], False
    with open(src, encoding="utf-8") as f:
        for line in f:
            if line.strip() == "#ifdef __USAGE":
                inside = True
            elif inside and line.strip() == "#endif":
                return "".join(lines)
            elif inside:
                lines.append(line)
    return None


def main():
    name, out = sys.argv[1], sys.argv[2]
    text = usage(name)
    if not text:
        sys.exit(1)
    with open(out, "w", encoding="utf-8") as f:
        f.write(text)


if __name__ == "__main__":
    main()
