#!/usr/bin/env python3
"""Receive pictures from a USB (UVC) camera on a board running NSK.

On the board:   runio /proc/boot/devusb 0xfc880000 4      (the camera's EHCI controller)
On the PC:      python3 tools/uvcview.py 192.168.1.142 --png camera.png

Prints a line per second and can store or show the pictures:

    --frames N      stop after N pictures (default: run until Ctrl-C)
    --png FILE      store the last picture as a PNG
    --raw FILE      store the last picture as it came (YUY2: Y0 U Y1 V, 2 bytes a pixel)
    --show          a live window (needs numpy, and opencv-python or tkinter with Pillow)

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
    grey = magic == b"Y8  "                 # a monochrome camera: one byte a pixel
    if magic not in (b"YUY2", b"Y8  ") or hbytes < HEADER.size or nbytes != width * height * (1 if grey else 2):
        raise ValueError("not a YUY2 or Y8 picture header: %r" % magic)
    if hbytes > HEADER.size:
        read_exactly(sock, hbytes - HEADER.size)
    data = read_exactly(sock, nbytes)
    if grey:                                # as YUY2 without colour, so that the rest is the same
        both = bytearray(b"\x80" * (2 * nbytes))
        both[0::2] = data
        data = bytes(both)
    return dict(width=width, height=height, number=number, time_us=time_us, damaged=damaged, data=data)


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


class Window:
    """A live window: OpenCV's if it is installed, else Tk with Pillow. Both need numpy.
    Closed with q or Esc, or by closing the window."""

    def __init__(self):
        try:
            import numpy
        except ImportError:
            sys.exit("--show needs numpy: pip install numpy")
        self.np = numpy
        self.cv2 = self.tk = None
        try:
            import cv2
            self.cv2 = cv2
            return
        except ImportError:
            pass
        try:
            import tkinter
            from PIL import Image, ImageTk
        except ImportError:
            sys.exit("--show needs opencv-python, or tkinter with Pillow")
        self.Image, self.ImageTk = Image, ImageTk
        self.tk = tkinter.Tk()
        self.tk.title("camera")
        self.label = tkinter.Label(self.tk)
        self.label.pack()
        self.open = True
        self.tk.protocol("WM_DELETE_WINDOW", self.close)
        self.tk.bind("q", lambda e: self.close())
        self.tk.bind("<Escape>", lambda e: self.close())

    def close(self):
        self.open = False

    def rgb(self, p):
        """YUY2 (Y0 U Y1 V) to RGB, BT.601."""
        np = self.np
        d = np.frombuffer(p["data"], np.uint8).reshape(p["height"], p["width"] // 2, 4).astype(np.int32)
        y = d[:, :, 0::2].reshape(p["height"], p["width"]) - 16
        u = np.repeat(d[:, :, 1], 2, axis=1) - 128
        v = np.repeat(d[:, :, 3], 2, axis=1) - 128
        out = np.empty((p["height"], p["width"], 3), np.int32)
        out[:, :, 0] = (298 * y + 409 * v + 128) >> 8
        out[:, :, 1] = (298 * y - 100 * u - 208 * v + 128) >> 8
        out[:, :, 2] = (298 * y + 516 * u + 128) >> 8
        return np.clip(out, 0, 255).astype(np.uint8)

    def show(self, p):
        """Put the picture in the window; False when the window was closed."""
        if self.cv2:
            img = self.np.frombuffer(p["data"], self.np.uint8).reshape(p["height"], p["width"], 2)
            self.cv2.imshow("camera", self.cv2.cvtColor(img, self.cv2.COLOR_YUV2BGR_YUY2))
            return self.cv2.waitKey(1) not in (27, ord("q"))
        if not self.open:
            return False
        self.photo = self.ImageTk.PhotoImage(self.Image.fromarray(self.rgb(p)))   # kept: Tk does not
        self.label.configure(image=self.photo)
        self.tk.update()
        return self.open


def main():
    ap = argparse.ArgumentParser(description="pictures from a UVC camera on an NSK board")
    ap.add_argument("host")
    ap.add_argument("--port", type=int, default=5151)
    ap.add_argument("--frames", type=int, default=0)
    ap.add_argument("--png")
    ap.add_argument("--raw")
    ap.add_argument("--show", action="store_true")
    a = ap.parse_args()

    window = Window() if a.show else None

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
            if window and not window.show(p):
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
