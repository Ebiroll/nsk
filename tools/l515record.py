#!/usr/bin/env python3
"""Records what an Intel RealSense L515 on a board running NSK sends while
the camera is moved: depth frames, colour pictures, motion samples and the
calibration, all with the board's clock, into one file for tools/l515merge.py.

On the board:   usb l515                 (or: run devu-uvc 1)
On the PC:      python3 tools/l515record.py 192.168.1.135 --seconds 20 --out walk.npz

Move the camera slowly while it records: a hand's width a second, and so
that each view still shows most of what the one before showed. Start and
end with a second of holding it still.

    --seconds N     how long (default 20)
    --colour-fps N  colour pictures read a second (default 3: the network
                    carries about 4 MB a second, and what the colour
                    pictures do not take is left for depth frames)
Needs numpy. The file holds: depth (frames x 480 x 640, 1/4 mm), depth_us,
colour (pictures x bytes, YUY2), colour_us, colour_size, imu (kind, x, y, z,
board us, sensor clock: accelerometer steps of 0.001 g, gyro steps of 0.1
degrees a second), calibration (the camera's tables as sent).
"""
import argparse
import struct
import sys
import time

import numpy as np

from l515cloud import Stream, fetch_calibration

SAMPLE = struct.Struct("<BBhhhQQ")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("host")
    ap.add_argument("--seconds", type=float, default=20)
    ap.add_argument("--colour-fps", type=float, default=3)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()

    cal, imu_sock = fetch_calibration(a.host)
    imu_sock.setblocking(False)
    depth = Stream(a.host, 5150, b"L515", 1 << 30)
    rgb = Stream(a.host, 5151, b"YUY2", 1 << 30, 1 / a.colour_fps)
    depth.start()
    rgb.start()
    print("recording %.0f s from %s: move the camera slowly" % (a.seconds, a.host), flush=True)

    frames, times, pictures, ptimes, imu = [], [], [], [], bytearray()
    size = (0, 0)
    empty = 0
    start = time.time()
    told = 0
    while time.time() - start < a.seconds:
        if depth.error or rgb.error:
            sys.exit("stream ended: %s" % (depth.error or rgb.error))
        time.sleep(0.02)                                    # the readers are threads: leave them the time
        try:
            while True:
                imu += imu_sock.recv(65536)
        except OSError:
            pass
        for t, w, h, data in depth.take():
            z = np.frombuffer(data, "<u2").reshape(h, w)
            if np.count_nonzero(z) > 0.02 * z.size:        # the lidar sends empty frames in between
                frames.append(z)
                times.append(t)
            else:
                empty += 1
        for t, w, h, data in rgb.take():
            pictures.append(np.frombuffer(data, np.uint8))
            ptimes.append(t)
            size = (w, h)
        if time.time() - start - told >= 5:
            told = time.time() - start
            print("  %2.0f s: %d depth frames, %d colour pictures, %d motion samples"
                  % (told, len(frames), len(pictures), len(imu) // SAMPLE.size), flush=True)
    n = len(imu) // SAMPLE.size
    samples = np.array([SAMPLE.unpack_from(imu, i * SAMPLE.size) for i in range(n)], dtype=np.int64).reshape(-1, 7)
    if not frames or not pictures:
        sys.exit("nothing recorded: %d depth frames, %d colour pictures" % (len(frames), len(pictures)))
    np.savez_compressed(a.out, depth=np.stack(frames), depth_us=np.array(times, np.int64),
                        colour=np.stack(pictures), colour_us=np.array(ptimes, np.int64),
                        colour_size=np.array(size), imu=samples[:, [0, 2, 3, 4, 5, 6]],
                        calibration=np.frombuffer(cal["raw"], np.uint8), depth_mirrored=0)
    print("stored %s: %d depth frames (%d empty ones left out), %d colour pictures, %d motion samples"
          % (a.out, len(frames), empty, len(pictures), n))


if __name__ == "__main__":
    main()
