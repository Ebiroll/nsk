#!/usr/bin/env python3
"""
mkifs.py -- build or list an image filesystem in the QNX IFS on-disk layout.

    tools/mkifs.py -o out.ifs rootdir       pack a directory tree
    tools/mkifs.py -l image.ifs             list an image and check its checksum

Written from the published description of the format (image_header, a list
of image_dirent records, file data, 32-bit checksum trailer). It produces a
plain, uncompressed, little-endian image with no startup header, i.e. what
QNX calls a non-bootable (secondary) IFS. No QNX code is used.

Not yet checked against QNX's own dumpifs: please run
    dumpifs out.ifs
from your SDP and compare with `mkifs.py -l out.ifs`.
"""
import argparse
import os
import stat
import struct
import sys

SIGNATURE = b"imagefs"
FLAG_BIGENDIAN, FLAG_READONLY, FLAG_INO_BITS = 0x01, 0x02, 0x04
HDR_FIXED = 88                      # header size without the mountpoint string
ATTR = struct.Struct("<HHIIIII")    # size, extattr_offset, ino, mode, gid, uid, mtime


def pad4(b):
    return b + b"\0" * (-len(b) % 4)


def dirent(ino, mode, mtime, body, uid=0, gid=0):
    body = pad4(body)
    return ATTR.pack(ATTR.size + len(body), 0, ino, mode, gid, uid, mtime) + body


def build(root, out, mountpoint="/", zero_time=False, elf_align=4096):
    entries = []                    # (path, lstat, kind)
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        rel = os.path.relpath(dirpath, root)
        rel = "" if rel == "." else rel.replace(os.sep, "/")
        entries.append((rel, os.lstat(dirpath), "dir"))
        for name in sorted(filenames):
            full = os.path.join(dirpath, name)
            st = os.lstat(full)
            path = f"{rel}/{name}" if rel else name
            if stat.S_ISLNK(st.st_mode):
                entries.append((path, st, "link"))
            elif stat.S_ISREG(st.st_mode):
                entries.append((path, st, "file"))
            else:
                print(f"mkifs.py: skipping {path} (not a file, directory or link)", file=sys.stderr)

    mnt = pad4(mountpoint.encode() + b"\0")
    dir_offset = HDR_FIXED + len(mnt)

    # First pass with zero offsets to learn the size of the directory.
    def directory(offsets):
        blob = b""
        for ino, (path, st, kind) in enumerate(entries, start=1):
            mtime = 0 if zero_time else int(st.st_mtime) & 0xFFFFFFFF
            perm = st.st_mode & 0o7777
            name = path.encode() + b"\0"
            if kind == "dir":
                blob += dirent(ino, stat.S_IFDIR | perm, mtime, name)
            elif kind == "link":
                target = os.readlink(os.path.join(root, path)).encode()
                body = struct.pack("<HH", len(name), len(target)) + name + target + b"\0"
                blob += dirent(ino, stat.S_IFLNK | 0o777, mtime, body)
            else:
                off, size = offsets.get(path, (0, 0))
                blob += dirent(ino, stat.S_IFREG | perm, mtime, struct.pack("<II", off, size) + name)
        return blob + b"\0\0\0\0"   # a record of size 0 ends the list

    hdr_dir_size = dir_offset + len(directory({}))

    data = b""
    offsets = {}
    for path, st, kind in entries:
        if kind != "file":
            continue
        with open(os.path.join(root, path), "rb") as f:
            content = f.read()
        # ELF files are page aligned so they can later be mapped in place
        align = elf_align if content[:4] == b"\x7fELF" else 4
        pos = hdr_dir_size + len(data)
        data += b"\0" * (-pos % align)
        offsets[path] = (hdr_dir_size + len(data), len(content))
        data += pad4(content)

    body = directory(offsets) + data
    image_size = dir_offset + len(body) + 4            # + checksum trailer
    header = (SIGNATURE + bytes([FLAG_READONLY | FLAG_INO_BITS]) +
              struct.pack("<3I", image_size, hdr_dir_size, dir_offset) +
              struct.pack("<4I", 0, 0, 0, 0) +          # boot_ino
              struct.pack("<2I", 0, 0) +                # script_ino, chain_paddr
              struct.pack("<10I", *([0] * 10)) +        # spare
              struct.pack("<I", 0) +                    # mountflags
              mnt)
    image = header + body
    total = sum(struct.unpack(f"<{len(image) // 4}I", image)) & 0xFFFFFFFF
    image += struct.pack("<I", (-total) & 0xFFFFFFFF)   # all words now sum to zero
    with open(out, "wb") as f:
        f.write(image)
    print(f"mkifs.py: {out}: {len(entries)} entries, {len(image)} bytes")


def listing(path):
    with open(path, "rb") as f:
        img = f.read()
    start = img.find(SIGNATURE)
    if start < 0:
        sys.exit("no imagefs signature found")
    img = img[start:]
    flags = img[7]
    if flags & FLAG_BIGENDIAN:
        sys.exit("big-endian images are not supported")
    image_size, hdr_dir_size, dir_offset = struct.unpack_from("<3I", img, 8)
    mnt = img[HDR_FIXED:dir_offset].split(b"\0")[0].decode()
    print(f"image at offset {start:#x}: size {image_size}, flags {flags:#x}, mountpoint {mnt}")
    print(f"{'offset':>8} {'size':>8}  {'mode':>6}  name")
    pos = dir_offset
    while pos < hdr_dir_size:
        size, _ext, _ino, mode, _gid, _uid, _mtime = ATTR.unpack_from(img, pos)
        if size == 0:
            break
        body = img[pos + ATTR.size:pos + size]
        if stat.S_ISDIR(mode):
            name = body.split(b"\0")[0].decode() or "(root)"
            print(f"{'-':>8} {'-':>8}  {mode:06o}  {name}/")
        elif stat.S_ISLNK(mode):
            sym_off, sym_size = struct.unpack_from("<HH", body)
            name = body[4:].split(b"\0")[0].decode()
            target = body[4 + sym_off:4 + sym_off + sym_size].decode()
            print(f"{'-':>8} {sym_size:>8}  {mode:06o}  {name} -> {target}")
        else:
            off, fsize = struct.unpack_from("<II", body)
            name = body[8:].split(b"\0")[0].decode()
            print(f"{off:>8x} {fsize:>8}  {mode:06o}  {name}")
        pos += size
    words = struct.unpack(f"<{image_size // 4}I", img[:image_size])
    print("checksum:", "ok" if sum(words) & 0xFFFFFFFF == 0 else "BAD")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-o", metavar="image", help="output image")
    ap.add_argument("-l", metavar="image", help="list an image")
    ap.add_argument("-m", metavar="mountpoint", default="/")
    ap.add_argument("-n", action="store_true", help="set all modification times to 0 (reproducible)")
    ap.add_argument("-a", metavar="bytes", type=int, default=4096, help="alignment of ELF files")
    ap.add_argument("rootdir", nargs="?")
    a = ap.parse_args()
    if a.l:
        listing(a.l)
    elif a.o and a.rootdir:
        build(a.rootdir, a.o, a.m, a.n, a.a)
    else:
        ap.error("need -o image rootdir, or -l image")


if __name__ == "__main__":
    main()
