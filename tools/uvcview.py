#!/usr/bin/env python3
"""Receive pictures from a USB (UVC) camera on a board running NSK.

On the board:   runio /proc/boot/devusb 0xfc880000 4      (the camera's EHCI controller)
On the PC:      python3 tools/uvcview.py 192.168.1.142 --png camera.png

Prints a line per second and can store or show the pictures:

    --frames N      stop after N pictures (default: run until Ctrl-C)
    --png FILE      store the last picture as a PNG
    --raw FILE      store the last picture as it came (YUY2: Y0 U Y1 V, 2 bytes a pixel)
    --show          a live window (needs numpy and opencv-python)

The pictures come as tools/l515view.py describes, with "YUY2" in place of
"L515". Only the standard library is needed, except for --show; with numpy
installed the PNG is made faster.
"""
import argparse
import socket
import struct
import sys
import time
import zlib

from l515view import HEADER, read_exactly


def read_picture(sock):
    magic, hbytes, width, height, number, nbytes, damaged, time_us = HEADER.unpack(
        read_exactly(sock, HEADER.size))
    if magic != b"YUY2" or hbytes < HEADER.size or nbytes != width * height * 2:
        raise ValueError("not a YUY2 picture header: %r" % magic)
    if hbytes > HEADER.size:
        read_exactly(sock, hbytes - HEADER.size)
    return dict(width=width, height=height, number=number, time_us=time_us,
                damaged=damaged, data=read_exactly(sock, nbytes))


def clamp(v):
    return 0 if v < 0 else 255 if v > 255 else int(v)


def to_rgb(pic):
    """YUY2 to RGB bytes (BT.601, as cameras send it)."""
    d = pic["data"]
    try:
        import numpy as np
    except ImportError:
        out = bytearray(len(d) // 2 * 3)
        o = 0
        for i in range(0, len(d), 4):
            u, v = d[i + 1] - 128, d[i + 3] - 128
            rr, gg, bb = 1.402 * v, -0.344 * u - 0.714 * v, 1.772 * u
            for y in (d[i], d[i + 2]):
                out[o] = clamp(y + rr)
                out[o + 1] = clamp(y + gg)
                out[o + 2] = clamp(y + bb)
                o += 3
        return bytes(out)
    a = np.frombuffer(d, np.uint8).reshape(-1, 4).astype(np.float32)
    y = a[:, [0, 2]].reshape(-1)
    u = np.repeat(a[:, 1] - 128, 2)
    v = np.repeat(a[:, 3] - 128, 2)
    rgb = np.stack([y + 1.402 * v, y - 0.344 * u - 0.714 * v, y + 1.772 * u], axis=1)
    return np.clip(rgb, 0, 255).astype(np.uint8).tobytes()


def write_png(path, pic):
    w, h = pic["width"], pic["height"]
    rgb = to_rgb(pic)
    rows = b"".join(b"\0" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def brightness(pic):
    y = pic["data"][0::2]
    return sum(y[::97]) / len(y[::97])


def main():
    ap = argparse.ArgumentParser(description="pictures from a UVC camera on an NSK board")
    ap.add_argument("host")
    ap.add_argument("--port", type=int, default=5151)
    ap.add_argument("--frames", type=int, default=0)
    ap.add_argument("--png")
    ap.add_argument("--raw")
    ap.add_argument("--show", action="store_true")
    a = ap.parse_args()

    if a.show:
        try:
            import cv2
            import numpy as np
        except ImportError:
            sys.exit("--show needs numpy and opencv-python: pip install numpy opencv-python")

    sock = socket.create_connection((a.host, a.port), timeout=10)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 22)
    print("connected to %s:%d" % (a.host, a.port))
    count = in_second = 0
    first = last = None
    start = mark = time.time()
    try:
        while not a.frames or count < a.frames:
            p = read_picture(sock)
            count += 1
            in_second += 1
            first = first or p
            last = p
            now = time.time()
            if a.show:
                img = np.frombuffer(p["data"], np.uint8).reshape(p["height"], p["width"], 2)
                cv2.imshow("camera", cv2.cvtColor(img, cv2.COLOR_YUV2BGR_YUY2))
                if cv2.waitKey(1) in (27, ord("q")):
                    break
            if now - mark >= 1:
                print("picture %6d: %4.1f a second, %d damaged, mean brightness %.0f of 255" % (
                    p["number"], in_second / (now - mark), p["damaged"], brightness(p)))
                in_second = 0
                mark = now
    except KeyboardInterrupt:
        pass
    except (EOFError, socket.timeout) as e:
        print("stopped:", e)
    sock.close()
    if not last:
        sys.exit("no picture received")
    took = time.time() - start
    made = last["number"] - first["number"] + 1
    cam_s = (last["time_us"] - first["time_us"]) / 1e6
    print("%d pictures in %.1f s (%.1f a second); the camera made %d in that time (%.1f a second), "
          "%d damaged" % (count, took, count / took, made, (made - 1) / cam_s if cam_s > 0 else 0,
                          last["damaged"]))
    print("last picture: %d x %d, mean brightness %.0f of 255" % (last["width"], last["height"], brightness(last)))
    if a.raw:
        open(a.raw, "wb").write(last["data"])
        print("stored", a.raw)
    if a.png:
        write_png(a.png, last)
        print("stored", a.png)


if __name__ == "__main__":
    main()
