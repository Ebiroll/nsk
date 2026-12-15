#!/usr/bin/env python3
"""Depth and colour from an Intel RealSense L515 on a board running NSK,
combined into a coloured 3D point cloud.

On the board:   usb l515                 (or: run devu-uvc 1 <colour size>)
On the PC:      python3 tools/l515cloud.py 192.168.1.135 --ply room.ply

The board sends depth frames on TCP port 5150 and colour pictures (YUY2) on
port 5151, each frame with the board's clock in its header, and the camera's
calibration and motion samples on port 5152. This program
reads both, takes --frames depth frames (the median of what each pixel
measured, which fills holes and calms the noise; the camera must stand
still for that), pairs them with the colour picture nearest in time, turns
every depth pixel into a point in space and gives it the colour the colour
camera saw there.

    --ply FILE      the point cloud (binary PLY, metres, x right, y up, z
                    towards the viewer): MeshLab, CloudCompare, Blender
    --splat FILE    the same points as 3D Gaussians, one small flat disc for
                    each (the PLY layout of "3D Gaussian Splatting"):
                    opens in SuperSplat and other splat viewers
    --npz FILE      the depth map in metres and the colour picture as numpy
                    arrays, for your own processing
    --png FILE      a check picture: colour, depth, colour laid on depth,
                    and the cloud seen from the left and from above
    --frames N      depth frames to combine (default 15)
    --near MM, --far MM   keep points in this range (default 200 to 6000)

The cameras' geometry is the camera's own calibration, which the board
reads from it and sends on port 5152: focal lengths and centres of both
cameras, the colour lens's distortion, and where the colour camera sits
relative to the depth camera. tools/l515imu.py prints it. With an older
driver on the board, or with --nominal, the L515's nominal geometry is used
instead, with the colour camera's field of view and centre fitted on one
scene with one camera; these adjust that one:
    --depth-fov H V     the depth picture's field of view, degrees (70 55)
    --rgb-fov H V       the colour picture's, for the full 16:9 sensor (67 41)
    --rgb-centre X Y    how far the colour picture's centre is from where
                        the depth camera looks, in pixels of a picture 640
                        wide: right, down (20 -15)
    --rgb-offset X Y Z  where the colour camera sits, seen from the depth
                        camera, in mm: right, down, forward (0 14 0)
Needs numpy.
"""
import argparse
import math
import socket
import struct
import sys
import threading
import time
import zlib

import numpy as np

HEADER = struct.Struct("<4sIHHIIIQ")
UNIT_M = 0.00025                        # a depth step: 1/4 mm


def parse_calibration(blob):
    """The camera's three tables, as the board sends them on port 5152:
    depth intrinsics (0x7f), colour intrinsics (0x81), depth to colour (0x82).
    Returns {"depth": {(w, h): (fx, fy, ppx, ppy)}, "colour": {(w, h): (fx, fy,
    ppx, ppy, [k1, k2, p1, p2, k3])}, "rotation": 3 x 3, "translation_mm": 3}."""
    tables = {}
    at = 0
    while at + 4 <= len(blob):
        n = struct.unpack_from("<I", blob, at)[0]
        t = blob[at + 4:at + 4 + n]
        at += 4 + n
        if n >= 4:
            tables[struct.unpack_from("<I", t)[0]] = t[4:]
    cal = {"depth": {}, "colour": {}, "rotation": np.eye(3), "translation_mm": np.zeros(3), "raw": bytes(blob)}
    t = tables.get(0x7f, b"")
    if len(t) >= 16:
        # 12 bytes of orientation, 2 reserved, 1 reserved, the count; then for each size the raw model
        # (the picture as it comes, on its side) and the world model (upright), 56 bytes each:
        # width, height, fx, fy, ppx, ppy, 5 distortion, zero-order x and y, a norm
        for i in range(t[15]):
            for j in (0, 1):
                o = 16 + (2 * i + j) * 56
                if o + 56 > len(t):
                    break
                w, h, fx, fy, ppx, ppy = struct.unpack_from("<ii4f", t, o)
                if j == 1 and w > 0:
                    cal["depth"][(w, h)] = (fx, fy, ppx, ppy)
    t = tables.get(0x81, b"")
    if len(t) >= 12:
        for i in range(t[11]):
            o = 12 + i * 44
            if o + 44 > len(t):
                break
            w, h, fx, fy, ppx, ppy = struct.unpack_from("<ii4f", t, o)
            cal["colour"][(w, h)] = (fx, fy, ppx, ppy, list(struct.unpack_from("<5f", t, o + 24)))
    t = tables.get(0x82, b"")
    if len(t) >= 48:
        f = struct.unpack_from("<12f", t)
        cal["rotation"] = np.array(f[:9]).reshape(3, 3)
        cal["translation_mm"] = np.array(f[9:])
    return cal


def fetch_calibration(host, port=5152, timeout=5):
    """Connects to the board's calibration and motion port. Returns the parsed
    calibration and the socket, on which the motion samples follow."""
    sock = socket.create_connection((host, port), timeout=timeout)
    magic, hbytes, _, _, _, nbytes, _, _ = HEADER.unpack(read_exactly(sock, HEADER.size))
    if magic != b"CALB":
        raise OSError("port %d does not send a calibration" % port)
    if hbytes > HEADER.size:
        read_exactly(sock, hbytes - HEADER.size)
    return parse_calibration(read_exactly(sock, nbytes)), sock


def read_exactly(sock, n):
    parts = []
    while n:
        b = sock.recv(min(n, 1 << 20))
        if not b:
            raise ConnectionError("the board closed the connection")
        parts.append(b)
        n -= len(b)
    return b"".join(parts)


class Stream(threading.Thread):
    """Reads frames from one port and keeps the newest ones with their times."""

    def __init__(self, host, port, magic, keep, pace=0):
        super().__init__(daemon=True)
        self.magic, self.keep = magic, keep
        self.pace = pace                # least seconds between two frames read: the board waits, and its
                                        # other stream gets the network
        self.frames = []                # (time in us, width, height, bytes)
        self.lock = threading.Lock()
        self.error = None
        self.count = 0
        self.sock = socket.create_connection((host, port), timeout=10)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)

    def run(self):
        try:
            last = 0
            while True:
                if self.pace:
                    time.sleep(max(0, last + self.pace - time.time()))
                    last = time.time()
                magic, hlen, w, h, number, nbytes, damaged, t = HEADER.unpack(read_exactly(self.sock, HEADER.size))
                if magic != self.magic:
                    raise ValueError("not a %s stream: %r" % (self.magic.decode(), magic))
                if hlen > HEADER.size:
                    read_exactly(self.sock, hlen - HEADER.size)
                data = read_exactly(self.sock, nbytes)
                with self.lock:
                    self.frames.append((t, w, h, data))
                    del self.frames[:-self.keep]
                    self.count += 1
        except Exception as e:          # the main thread reports it
            self.error = e

    def snapshot(self):
        with self.lock:
            return list(self.frames)

    def take(self):
        """The frames since the last call, and forgets them."""
        with self.lock:
            frames, self.frames = self.frames, []
            return frames


def yuy2_to_rgb(data, w, h):
    p = np.frombuffer(data, np.uint8).reshape(h, w // 2, 4).astype(np.float32)
    y = np.empty((h, w), np.float32)
    y[:, 0::2], y[:, 1::2] = p[:, :, 0], p[:, :, 2]
    u = np.repeat(p[:, :, 1], 2, axis=1) - 128
    v = np.repeat(p[:, :, 3], 2, axis=1) - 128
    rgb = np.stack([y + 1.402 * v, y - 0.344 * u - 0.714 * v, y + 1.772 * u], axis=2)
    return np.clip(rgb, 0, 255).astype(np.uint8)


def write_png(path, rgb):
    h, w, _ = rgb.shape
    raw = np.concatenate([np.zeros((h, 1), np.uint8), rgb.reshape(h, w * 3)], axis=1).tobytes()

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def depth_colours(z, near, far):
    """Metres to colours: near red, far blue, nothing black."""
    t = np.clip((z - near) / (far - near), 0, 1)
    rgb = np.stack([np.clip(1.5 - 3 * t, 0, 1), np.clip(1.5 - np.abs(3 * t - 1.5), 0, 1),
                    np.clip(3 * t - 1.5, 0, 1)], axis=2)
    rgb[z <= 0] = 0
    return (rgb * 255).astype(np.uint8)


def view(points, colours, yaw, pitch, w, h, f):
    """The cloud as a picture, seen after turning it about its middle."""
    c = np.median(points, axis=0)
    p = points - c
    cy, sy, cp, sp = math.cos(yaw), math.sin(yaw), math.cos(pitch), math.sin(pitch)
    r = np.array([[cy, 0, sy], [0, 1, 0], [-sy, 0, cy]]) @ np.array([[1, 0, 0], [0, cp, -sp], [0, sp, cp]])
    p = p @ r.T + c
    z = p[:, 2]
    ok = z > 0.05
    u = (p[ok, 0] * f / z[ok] + w / 2).astype(np.int32)
    v = (p[ok, 1] * f / z[ok] + h / 2).astype(np.int32)
    zz, cc = z[ok], colours[ok]
    inside = (u >= 0) & (u < w - 1) & (v >= 0) & (v < h - 1)
    u, v, zz, cc = u[inside], v[inside], zz[inside], cc[inside]
    order = np.argsort(-zz)             # far ones first, so near ones are drawn over them
    img = np.full((h, w, 3), 24, np.uint8)
    for du in (0, 1):
        for dv in (0, 1):
            img[v[order] + dv, u[order] + du] = cc[order]
    return img


def write_ply(path, points, colours):
    rec = np.empty(len(points), dtype=[("x", "<f4"), ("y", "<f4"), ("z", "<f4"),
                                       ("r", "u1"), ("g", "u1"), ("b", "u1")])
    rec["x"], rec["y"], rec["z"] = points[:, 0], -points[:, 1], -points[:, 2]
    rec["r"], rec["g"], rec["b"] = colours[:, 0], colours[:, 1], colours[:, 2]
    with open(path, "wb") as f:
        f.write(("ply\nformat binary_little_endian 1.0\ncomment Intel RealSense L515 through NSK, metres\n"
                 "element vertex %d\nproperty float x\nproperty float y\nproperty float z\n"
                 "property uchar red\nproperty uchar green\nproperty uchar blue\nend_header\n" % len(points)).encode())
        f.write(rec.tobytes())


def write_splat(path, points, colours, size):
    """One Gaussian for each point: a disc as wide as the pixel that measured it, thin along the view."""
    names = ["x", "y", "z", "nx", "ny", "nz", "f_dc_0", "f_dc_1", "f_dc_2", "opacity",
             "scale_0", "scale_1", "scale_2", "rot_0", "rot_1", "rot_2", "rot_3"]
    a = np.zeros((len(points), len(names)), "<f4")
    a[:, 0], a[:, 1], a[:, 2] = points[:, 0], -points[:, 1], -points[:, 2]
    a[:, 6:9] = (colours.astype(np.float32) / 255 - 0.5) / 0.28209479        # the constant term of the colour
    a[:, 9] = math.log(0.97 / 0.03)                                         # opacity 0.97, before the sigmoid
    a[:, 10] = a[:, 11] = np.log(size)                                      # sizes are stored as logarithms
    a[:, 12] = np.log(size * 0.2)
    a[:, 13] = 1                                                            # no rotation: thin along z
    with open(path, "wb") as f:
        f.write(("ply\nformat binary_little_endian 1.0\nelement vertex %d\n" % len(points)).encode())
        f.write("".join("property float %s\n" % n for n in names).encode() + b"end_header\n")
        f.write(a.tobytes())


def main():
    ap = argparse.ArgumentParser(description="L515 depth and colour from an NSK board, as a coloured point cloud")
    ap.add_argument("host")
    ap.add_argument("--frames", type=int, default=15)
    ap.add_argument("--ply")
    ap.add_argument("--splat")
    ap.add_argument("--png")
    ap.add_argument("--near", type=float, default=200)
    ap.add_argument("--far", type=float, default=6000)
    ap.add_argument("--depth-fov", type=float, nargs=2, default=(70.0, 55.0), metavar=("H", "V"))
    ap.add_argument("--rgb-fov", type=float, nargs=2, default=(67.0, 41.0), metavar=("H", "V"))
    ap.add_argument("--rgb-centre", type=float, nargs=2, default=(20.0, -15.0), metavar=("X", "Y"))
    ap.add_argument("--rgb-offset", type=float, nargs=3, default=(0.0, 14.0, 0.0), metavar=("X", "Y", "Z"))
    ap.add_argument("--timeout", type=float, default=30)
    ap.add_argument("--nominal", action="store_true",
                    help="do not use the camera's own calibration, but the nominal fields of view")
    ap.add_argument("--npz", help="store the depth map (metres) and the colour picture for later use (numpy)")
    ap.add_argument("--depth-turn", type=int, default=0, choices=(0, 180),
                    help="turn the depth picture by this much before use")
    a = ap.parse_args()

    cal = None
    if not a.nominal:
        try:
            cal, cal_sock = fetch_calibration(a.host)
            cal_sock.close()
        except OSError as e:
            print("no calibration from port 5152 (%s): the nominal geometry is used" % e)

    depth = Stream(a.host, 5150, b"L515", 200)
    rgb = Stream(a.host, 5151, b"YUY2", 60)
    depth.start()
    rgb.start()
    print("connected to %s: depth on port 5150, colour on 5151" % a.host)

    # depth frames that hold a picture: the lidar sends empty ones in between
    start = time.time()
    good = []
    seen = 0
    while len(good) < a.frames:
        if depth.error or rgb.error:
            sys.exit("stream ended: %s" % (depth.error or rgb.error))
        if time.time() - start > a.timeout:
            if not good:
                sys.exit("no depth frame with a picture in %.0f s (%d frames came)" % (a.timeout, depth.count))
            break
        frames = depth.snapshot()
        for t, w, h, data in frames:
            if t <= seen:
                continue
            seen = t
            z = np.frombuffer(data, "<u2").reshape(h, w)
            if np.count_nonzero(z) > 0.02 * z.size:
                good.append((t, z))
        time.sleep(0.02)
    good = good[:a.frames]
    time.sleep(0.15)                     # a colour picture after the last depth frame may still be on its way
    pictures = rgb.snapshot()
    if not pictures:
        sys.exit("no colour picture came (is the board's driver the one with both streams?)")
    secs = time.time() - start
    print("%d depth frames with a picture of %d received, %d colour pictures, in %.1f s"
          % (len(good), depth.count, rgb.count, secs))

    # each pixel: the median of what it measured, over the frames in which it measured something
    stack = np.stack([z for _, z in good]).astype(np.float32)
    stack[stack == 0] = np.nan
    with np.errstate(all="ignore"):
        import warnings
        with warnings.catch_warnings():
            warnings.simplefilter("ignore")
            zmap = np.nanmedian(stack, axis=0) * UNIT_M
            seen_in = np.count_nonzero(~np.isnan(stack), axis=0)
    zmap[np.isnan(zmap)] = 0
    if a.depth_turn == 180:
        zmap, seen_in = zmap[::-1, ::-1].copy(), seen_in[::-1, ::-1]
    zmap[seen_in < max(1, len(good) // 3)] = 0          # seen in too few frames: noise
    zmap[(zmap < a.near / 1000) | (zmap > a.far / 1000)] = 0
    h, w = zmap.shape

    mid = good[len(good) // 2][0]
    pt, pw, ph, pdata = min(pictures, key=lambda p: abs(p[0] - mid))
    picture = yuy2_to_rgb(pdata, pw, ph)
    print("depth %d x %d, %.1f %% of the pixels measured; colour %d x %d, %.0f ms from the middle depth frame"
          % (w, h, 100 * np.count_nonzero(zmap) / zmap.size, pw, ph, abs(pt - mid) / 1000))

    if a.npz:
        extra = {}
        if cal and (w, h) in cal["depth"] and (pw, ph) in cal["colour"]:
            extra = dict(depth_intrinsics=np.array(cal["depth"][(w, h)]),          # fx fy ppx ppy, as in the camera
                         colour_intrinsics=np.array(cal["colour"][(pw, ph)][:4]),
                         colour_distortion=np.array(cal["colour"][(pw, ph)][4]),   # k1 k2 p1 p2 k3
                         depth_to_colour_rotation=cal["rotation"],
                         depth_to_colour_translation_mm=cal["translation_mm"])
        np.savez_compressed(a.npz, depth_m=zmap, colour=picture, depth_time_us=mid, colour_time_us=pt, **extra)
        print("stored", a.npz)

    v, u = np.nonzero(zmap)
    z = zmap[v, u]
    if cal and (w, h) in cal["depth"] and (pw, ph) in cal["colour"]:
        # The camera's own calibration, as its tables give it: the depth picture's focal lengths and
        # centre, and the rotation and translation that lead from the depth camera to the colour
        # camera. (Checked on a scene that is not symmetric: this reading lays the outlines in the
        # depth picture on the edges in the colour picture, each other one is 12 to 40 pixels off.)
        fx, fy, ppx, ppy = cal["depth"][(w, h)]
        points = np.stack([(u - ppx) / fx * z, (v - ppy) / fy * z, z], axis=1)
        rfx, rfy, rpx, rpy, (k1, k2, p1, p2, k3) = cal["colour"][(pw, ph)]
        pc = points @ cal["rotation"].T + cal["translation_mm"] / 1000
        x, y = pc[:, 0] / pc[:, 2], pc[:, 1] / pc[:, 2]
        r2 = x * x + y * y                                  # the lens: Brown-Conrady
        f = 1 + k1 * r2 + k2 * r2 * r2 + k3 * r2 * r2 * r2
        x, y = x * f, y * f
        x, y = x + 2 * p1 * x * y + p2 * (r2 + 2 * x * x), y + 2 * p2 * x * y + p1 * (r2 + 2 * y * y)
        cu = np.round(x * rfx + rpx).astype(np.int32)
        cv = np.round(y * rfy + rpy).astype(np.int32)
        print("geometry: the camera's own calibration (depth fx %.1f fy %.1f, colour fx %.1f fy %.1f)"
              % (fx, fy, rfx, rfy))
    else:
        # depth pixel -> point in space (metres; x right, y down, z forward, as the depth camera sees it)
        fx = (w / 2) / math.tan(math.radians(a.depth_fov[0] / 2))
        fy = (h / 2) / math.tan(math.radians(a.depth_fov[1] / 2))
        points = np.stack([(u - w / 2 + 0.5) / fx * z, (v - h / 2 + 0.5) / fy * z, z], axis=1)
        # the same point as the colour camera sees it. Its field of view is given for the full 16:9
        # sensor; a 4:3 picture is cut from its middle, so the pixels per degree go by the height.
        full_w = ph * 16 / 9
        rfx = (full_w / 2) / math.tan(math.radians(a.rgb_fov[0] / 2))
        rfy = (ph / 2) / math.tan(math.radians(a.rgb_fov[1] / 2))
        pc = points - np.array(a.rgb_offset) / 1000
        k = full_w / 640                    # --rgb-centre is in pixels of a picture 640 wide
        cu = np.round(pc[:, 0] * rfx / pc[:, 2] + pw / 2 - 0.5 + a.rgb_centre[0] * k).astype(np.int32)
        cv = np.round(pc[:, 1] * rfy / pc[:, 2] + ph / 2 - 0.5 + a.rgb_centre[1] * k).astype(np.int32)
        print("geometry: nominal fields of view (--depth-fov, --rgb-fov, --rgb-centre, --rgb-offset)")
    inside = (cu >= 0) & (cu < pw) & (cv >= 0) & (cv < ph)
    points, z, u, v = points[inside], z[inside], u[inside], v[inside]
    colours = picture[cv[inside], cu[inside]]
    print("%d points with a colour (%d outside the colour picture)" % (len(points), int((~inside).sum())))
    if not len(points):
        sys.exit("nothing to store")

    if a.ply:
        write_ply(a.ply, points, colours)
        print("stored", a.ply)
    if a.splat:
        write_splat(a.splat, points, colours, z / fx * 0.75)
        print("stored", a.splat)
    if a.png:
        tw, th = 480, 360
        def fit(img):
            ys = (np.arange(th) * img.shape[0] / th).astype(int)
            xs = (np.arange(tw) * img.shape[1] / tw).astype(int)
            return img[ys][:, xs]
        on_depth = np.zeros((h, w, 3), np.uint8)
        on_depth[v, u] = colours
        f = fx * tw / w
        top = np.concatenate([fit(picture), fit(depth_colours(zmap, a.near / 1000, min(a.far / 1000, 4.0))),
                              fit(on_depth)], axis=1)
        bottom = np.concatenate([view(points, colours, 0, 0, tw, th, f), view(points, colours, math.radians(30), 0, tw, th, f),
                                 view(points, colours, 0, math.radians(35), tw, th, f)], axis=1)
        write_png(a.png, np.concatenate([top, bottom], axis=0))
        print("stored", a.png, "(top: colour, depth, colour on depth; bottom: the cloud from the front, the left, above)")


if __name__ == "__main__":
    main()
