#!/usr/bin/env python3
"""The motion sensor (accelerometer and gyro) and the calibration of an
Intel RealSense L515 on a board running NSK.

On the board:   usb l515                 (or: run devu-uvc 1)
On the PC:      python3 tools/l515imu.py 192.168.1.135 [--seconds 5] [--csv imu.csv]

The board sends on TCP port 5152 first the camera's own calibration tables
and then the motion samples as they come: 24 bytes each (kind: 1 the
accelerometer, 2 the gyro; state; x, y, z; the board's clock in us; the
camera's own clock). An accelerometer step is 0.001 g, a gyro step 0.1
degrees a second.

This program prints the calibration, then for --seconds the rates and the
mean and spread of both sensors, and how the camera is tilted (at rest the
accelerometer shows which way is up). --csv stores every sample. Needs numpy.
"""
import argparse
import math
import struct
import sys
import time

import numpy as np

from l515cloud import fetch_calibration

SAMPLE = struct.Struct("<BBhhhQQ")
ACCEL_G = 0.001
GYRO_DEG_S = 0.1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("host")
    ap.add_argument("--seconds", type=float, default=5)
    ap.add_argument("--csv")
    a = ap.parse_args()

    cal, sock = fetch_calibration(a.host)
    print("depth camera (upright pictures):")
    for (w, h), (fx, fy, ppx, ppy) in sorted(cal["depth"].items()):
        print("  %4d x %-4d  fx %.2f fy %.2f  centre %.2f %.2f  (%.1f x %.1f degrees)"
              % (w, h, fx, fy, ppx, ppy, 2 * math.degrees(math.atan(w / 2 / fx)),
                 2 * math.degrees(math.atan(h / 2 / fy))))
    print("colour camera:")
    for (w, h), (fx, fy, ppx, ppy, d) in sorted(cal["colour"].items()):
        print("  %4d x %-4d  fx %.2f fy %.2f  centre %.2f %.2f  (%.1f x %.1f degrees)"
              % (w, h, fx, fy, ppx, ppy, 2 * math.degrees(math.atan(w / 2 / fx)),
                 2 * math.degrees(math.atan(h / 2 / fy))))
    if cal["colour"]:
        print("  distortion k1 k2 p1 p2 k3: " + " ".join("%.5f" % x for x in d))
    print("depth to colour: translation %s mm, rotation" % np.round(cal["translation_mm"], 2))
    for row in cal["rotation"]:
        print("  " + " ".join("%9.6f" % x for x in row))

    sock.settimeout(3)
    data = bytearray()
    end = time.time() + a.seconds
    try:
        while time.time() < end:
            data += sock.recv(65536)
    except OSError as e:
        print("no more samples:", e)
    n = len(data) // SAMPLE.size
    rows = [SAMPLE.unpack_from(data, i * SAMPLE.size) for i in range(n)]
    if a.csv:
        with open(a.csv, "w") as f:
            f.write("kind,state,x,y,z,board_us,sensor_time\n")
            for r in rows:
                f.write(",".join(str(x) for x in r) + "\n")
        print("stored", a.csv)
    for kind, name, unit, step in ((1, "accelerometer", "g", ACCEL_G), (2, "gyro", "deg/s", GYRO_DEG_S)):
        r = [x for x in rows if x[0] == kind]
        if len(r) < 2:
            print("%s: %d samples" % (name, len(r)))
            continue
        v = np.array([x[2:5] for x in r], float) * step
        st = np.array([x[6] for x in r], float)
        board = (r[-1][5] - r[0][5]) / 1e6
        tick = np.median(np.diff(st))
        print("%s: %d samples, %.0f a second by the board's clock; the camera's clock steps %.0f a sample"
              % (name, len(r), (len(r) - 1) / board if board > 0 else 0, tick))
        print("  mean %s %s, spread %s" % (np.round(v.mean(0), 4), unit, np.round(v.std(0), 4)))
        if kind == 1:
            g = v.mean(0)
            # at rest the sensor shows what holds it up: the opposite of gravity. Its x and z point
            # opposite to the camera's (x right, y down, z forward).
            up = g / np.linalg.norm(g) * np.array([-1, 1, -1])
            print("  length %.4f g; up is along (%.3f %.3f %.3f) in the camera's axes: the camera looks %.1f degrees %s"
                  % (np.linalg.norm(g), *up, abs(math.degrees(math.asin(max(-1.0, min(1.0, up[2]))))),
                     "down" if up[2] < 0 else "up"))


if __name__ == "__main__":
    main()
