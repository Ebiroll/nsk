#!/usr/bin/env python3
"""Receive depth frames from an Intel RealSense L515 on a board running NSK.

On the board:   runio /proc/boot/devusb 0xfc400000 3
On the PC:      python3 tools/l515view.py 192.168.1.142

Prints a line per second (frames a second, how many the board skipped, how
much of the picture holds a depth), and can store or show the frames:

    --frames N      stop after N frames (default: run until Ctrl-C)
    --png FILE      store the last frame as a PNG, colour by distance
    --gray FILE     store it as a 16-bit grey PNG, the value is the distance in
                    1/4 mm (0.25 mm a step): opens in GIMP 2.10 and later
    --ply FILE      store it as a point cloud (ASCII PLY, metres, coloured by
                    distance): opens in MeshLab, CloudCompare and Blender
    --raw FILE      store the last frame as it came (640 x 480, 16 bits LE)
    --show          a live window (needs numpy and opencv-python)
    --near MM, --far MM   the range the colours cover (default 250 to 4000)

Each frame on the wire is a 32-byte header and then the picture:
    "L515", header bytes, width, height (16 bits each), frame number,
    picture bytes, damaged frames, time since boot in microseconds (64 bits)
followed by width x height 16-bit little-endian depths in units of 1/4 mm,
0 where the lidar measured nothing. Only the standard library is needed,
except for --show.
"""
import argparse
import socket
import struct
import sys
import time
import zlib

HEADER = struct.Struct("<4sIHHIIIQ")
UNIT_MM = 0.25


def read_exactly(sock, n):
    parts = []
    while n:
        b = sock.recv(min(n, 1 << 20))
        if not b:
            raise EOFError("the board closed the connection")
        parts.append(b)
        n -= len(b)
    return b"".join(parts)


def read_frame(sock):
    magic, hbytes, width, height, number, nbytes, damaged, time_us = HEADER.unpack(
        read_exactly(sock, HEADER.size))
    if magic != b"L515" or hbytes < HEADER.size or nbytes != width * height * 2:
        raise ValueError("not a frame header: %r" % magic)
    if hbytes > HEADER.size:
        read_exactly(sock, hbytes - HEADER.size)
    return dict(width=width, height=height, number=number, time_us=time_us,
                damaged=damaged, data=read_exactly(sock, nbytes))


def depths(frame):
    return struct.unpack("<%dH" % (frame["width"] * frame["height"]), frame["data"])


def colour(mm, near, far):
    """Near is red, far is blue, nothing is black."""
    if mm <= 0:
        return (0, 0, 0)
    t = min(max((mm - near) / (far - near), 0.0), 1.0)
    if t < 0.5:
        return (int(255 * (1 - 2 * t)), int(255 * 2 * t), 0)
    return (0, int(255 * (2 - 2 * t)), int(255 * (2 * t - 1)))


def write_png(path, frame, near, far):
    w, h = frame["width"], frame["height"]
    table = {}
    rows = bytearray()
    d = depths(frame)
    for y in range(h):
        rows.append(0)
        for v in d[y * w:(y + 1) * w]:
            c = table.get(v)
            if c is None:
                c = table[v] = bytes(colour(v * UNIT_MM, near, far))
            rows += c

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(bytes(rows))) + chunk(b"IEND", b""))


def write_gray_png(path, frame):
    """16 bits a pixel, the depth as it came (PNG wants big-endian)."""
    w, h = frame["width"], frame["height"]
    d = frame["data"]
    swapped = bytearray(len(d))
    swapped[0::2] = d[1::2]
    swapped[1::2] = d[0::2]
    rows = b"".join(b"\0" + bytes(swapped[y * w * 2:(y + 1) * w * 2]) for y in range(h))

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 16, 0, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


# The L515's depth camera sees 70 x 55 degrees (the board sends the picture
# upright, 640 x 480). These are the data sheet's angles, not this camera's
# calibration: good to a few per cent.
FOV_ACROSS, FOV_DOWN = 70.0, 55.0


def write_ply(path, frame, near, far):
    """One point per pixel with a depth: x right, y up, z away, in metres."""
    import math
    w, h = frame["width"], frame["height"]
    fx = (w / 2) / math.tan(math.radians(FOV_ACROSS / 2))
    fy = (h / 2) / math.tan(math.radians(FOV_DOWN / 2))
    d = depths(frame)
    lines = []
    for y in range(h):
        for x in range(w):
            v = d[y * w + x]
            if v:
                z = v * UNIT_MM / 1000.0
                r, g, b = colour(v * UNIT_MM, near, far)
                lines.append("%.4f %.4f %.4f %d %d %d\n" % (
                    (x - w / 2 + 0.5) * z / fx, -(y - h / 2 + 0.5) * z / fy, z, r, g, b))
    with open(path, "w") as f:
        f.write("ply\nformat ascii 1.0\ncomment Intel RealSense L515 depth frame, NSK\n"
                "element vertex %d\nproperty float x\nproperty float y\nproperty float z\n"
                "property uchar red\nproperty uchar green\nproperty uchar blue\nend_header\n" % len(lines))
        f.writelines(lines)
    return len(lines)


def summary(frame):
    d = [v for v in depths(frame) if v]
    if not d:
        return "no depth anywhere"
    d.sort()
    n = frame["width"] * frame["height"]
    return "%4.1f %% with depth, median %.0f mm, %.0f to %.0f mm" % (
        100.0 * len(d) / n, d[len(d) // 2] * UNIT_MM, d[len(d) // 100] * UNIT_MM,
        d[-1 - len(d) // 100] * UNIT_MM)


def store(a, last):
    if a.raw:
        open(a.raw, "wb").write(last["data"])
        print("stored", a.raw)
    if a.png:
        write_png(a.png, last, a.near, a.far)
        print("stored", a.png)
    if a.gray:
        write_gray_png(a.gray, last)
        print("stored", a.gray)
    if a.ply:
        print("stored %s: %d points" % (a.ply, write_ply(a.ply, last, a.near, a.far)))


def main():
    ap = argparse.ArgumentParser(description="L515 depth frames from an NSK board")
    ap.add_argument("host")
    ap.add_argument("--port", type=int, default=5150)
    ap.add_argument("--frames", type=int, default=0)
    ap.add_argument("--png")
    ap.add_argument("--raw")
    ap.add_argument("--gray")
    ap.add_argument("--ply")
    ap.add_argument("--file", action="store_true",
                    help="HOST is a stored raw frame (640 x 480), not a board")
    ap.add_argument("--show", action="store_true")
    ap.add_argument("--near", type=float, default=250)
    ap.add_argument("--far", type=float, default=4000)
    a = ap.parse_args()

    if a.show:
        try:
            import cv2
            import numpy as np
        except ImportError:
            sys.exit("--show needs numpy and opencv-python: pip install numpy opencv-python")

    if a.file:
        data = open(a.host, "rb").read()
        last = dict(width=640, height=480, number=0, time_us=0, damaged=0, data=data)
        print("%s: %d x %d, %s" % (a.host, last["width"], last["height"], summary(last)))
        store(a, last)
        return

    sock = socket.create_connection((a.host, a.port), timeout=10)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 22)
    print("connected to %s:%d" % (a.host, a.port))
    count = in_second = nbytes = 0
    first = last = None
    start = mark = time.time()
    try:
        while not a.frames or count < a.frames:
            f = read_frame(sock)
            count += 1
            in_second += 1
            nbytes += len(f["data"]) + HEADER.size
            first = first or f
            last = f
            now = time.time()
            if a.show:
                z = np.frombuffer(f["data"], "<u2").reshape(f["height"], f["width"]).astype(np.float32) * UNIT_MM
                t = np.clip((z - a.near) / (a.far - a.near), 0, 1)
                img = cv2.applyColorMap((255 * (1 - t)).astype(np.uint8), cv2.COLORMAP_JET)
                img[z == 0] = 0
                cv2.imshow("L515 depth", img)
                if cv2.waitKey(1) in (27, ord("q")):
                    break
            if now - mark >= 1:
                print("frame %6d: %4.1f frames/s, %5.1f Mbit/s, %d damaged; %s" % (
                    f["number"], in_second / (now - mark), nbytes * 8 / 1e6 / (now - mark),
                    f["damaged"], summary(f)))
                in_second = nbytes = 0
                mark = now
    except KeyboardInterrupt:
        pass
    except (EOFError, socket.timeout) as e:
        print("stopped:", e)
    sock.close()
    if not last:
        sys.exit("no frame received")
    took = time.time() - start
    made = last["number"] - first["number"] + 1
    print("%d frames in %.1f s (%.1f a second); the camera made %d in that time (%.1f a second), "
          "%d damaged" % (count, took, count / took, made,
                          made / max((last["time_us"] - first["time_us"]) / 1e6, 1e-6) if count > 1 else 0,
                          last["damaged"]))
    print("last frame: %d x %d, %s" % (last["width"], last["height"], summary(last)))
    store(a, last)


if __name__ == "__main__":
    main()
