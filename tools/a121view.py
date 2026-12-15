#!/usr/bin/env python3
"""Sparse IQ frames of an Acconeer A121 radar, from a121_iq on NSK (TCP port
5121), from the ESP32 firmware's USB port, or from a saved capture.

    python3 tools/a121view.py 192.168.1.135                 live window
    python3 tools/a121view.py 192.168.1.135 --seconds 5 --png radar.png --save radar.bin
    python3 tools/a121view.py radar.bin --png radar.png     a capture again
    python3 tools/a121view.py /dev/ttyACM0                  the ESP32's stream

Four panels: amplitude against range (mean of the frame's sweeps, added
coherently), range against time (waterfall), range-Doppler (the sweeps of a
frame through an FFT) and the phase of the strongest reflection against time.
It prints the reflections it finds. Needs numpy; matplotlib for pictures.

A frame: a 32 byte header (magic 0xA121F00D, version, header length, frame
number, time in us, sweeps, points, start point, step length, payload bytes,
sweep rate in Hz), then sweeps x points samples of int16 real, int16
imaginary. A point is 2.5 mm.
"""
import argparse
import os
import socket
import struct
import sys

import numpy as np

MAGIC = b"\x0d\xf0\x21\xa1"
HEADER = struct.Struct("<IHHIIHHHHII")
POINT_M = 0.0025
WAVELENGTH_M = 0.00496          # 60.5 GHz


class Source:
    """Frames from host[:port], a serial device or a file."""

    def __init__(self, where, save=None):
        self.sock = self.file = None
        if os.path.exists(where):
            self.file = open(where, "rb", buffering=0)
        else:
            host, _, port = where.partition(":")
            self.sock = socket.create_connection((host, int(port or 5121)), timeout=5)
        self.buf = b""
        self.save = open(save, "wb") if save else None

    def more(self):
        d = self.sock.recv(65536) if self.sock else self.file.read(65536)
        if not d:
            raise EOFError
        self.buf += d

    def frame(self):
        """(header fields, complex array sweeps x points); EOFError at the end"""
        while True:
            i = self.buf.find(MAGIC)
            if i < 0:
                self.buf = self.buf[-3:]
                self.more()
                continue
            self.buf = self.buf[i:]
            while len(self.buf) < HEADER.size:
                self.more()
            (_, version, hlen, number, t_us, sweeps, points, start, step, nbytes, rate) = HEADER.unpack_from(self.buf)
            if hlen != HEADER.size or nbytes != sweeps * points * 4 or not nbytes:
                self.buf = self.buf[4:]         # the magic by chance, inside data
                continue
            while len(self.buf) < hlen + nbytes:
                self.more()
            raw = self.buf[:hlen + nbytes]
            self.buf = self.buf[hlen + nbytes:]
            if self.save:
                self.save.write(raw)
            v = np.frombuffer(raw, dtype="<i2", offset=hlen).astype(np.float32)
            iq = (v[0::2] + 1j * v[1::2]).reshape(sweeps, points)
            return dict(number=number, t_us=t_us, sweeps=sweeps, points=points, start=start, step=step,
                        rate=rate or 0), iq


def ranges(h):
    return (h["start"] + np.arange(h["points"]) * h["step"]) * POINT_M


def peaks(profile, r, floor, count=6, near=0.0):
    """maxima of the amplitude profile above `floor` that stand out of the 0.2 m around them, strongest first"""
    out = []
    p = np.convolve(profile, np.ones(3) / 3, mode="same")
    w = max(2, int(round(0.1 / (r[1] - r[0]))))
    for i in range(1, len(p) - 1):
        lo, hi = max(0, i - w), min(len(p), i + w + 1)
        if r[i] >= near and p[i] > floor and p[i] == p[lo:hi].max() and p[i] > 1.3 * p[lo:hi].min():
            a, b, c = p[i - 1], p[i], p[i + 1]
            d = 0.5 * (a - c) / (a - 2 * b + c) if a - 2 * b + c else 0.0     # a parabola: finer than a bin
            out.append((float(profile[i]), float(r[i] + d * (r[1] - r[0]))))
    return sorted(out, reverse=True)[:count]


def floor_of(profile):
    return float(np.percentile(profile, 20))


def doppler(iq):
    """range-Doppler magnitude: Doppler bins x points, zero velocity in the middle"""
    w = np.hanning(iq.shape[0])[:, None]
    return np.abs(np.fft.fftshift(np.fft.fft((iq - iq.mean(axis=0)) * w, axis=0), axes=0))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("source", help="board address[:port], a serial device or a capture file")
    ap.add_argument("--seconds", type=float, default=0, help="stop after this long (default: live, until the window closes)")
    ap.add_argument("--png", help="write the four panels to this picture instead of a window")
    ap.add_argument("--save", help="write the frames as they came to this file")
    ap.add_argument("--near", type=float, default=0.6, help="ignore reflections closer than this, m (the sensor's own pulse leaking into the receiver)")
    a = ap.parse_args()
    src = Source(a.source, a.save)

    if not a.png and not a.seconds:
        return live(src, a)
    frames, heads = [], []
    try:
        while True:
            h, iq = src.frame()
            frames.append(iq)
            heads.append(h)
            if a.seconds and (h["t_us"] - heads[0]["t_us"]) % 2**32 >= a.seconds * 1e6:
                break
    except (EOFError, socket.timeout):
        pass
    if not frames:
        sys.exit("no frames")
    h = heads[0]
    r = ranges(h)
    cube = np.stack(frames)                                 # frames x sweeps x points
    span = (heads[-1]["t_us"] - h["t_us"]) % 2**32 / 1e6
    print("%d frames in %.1f s (%.1f a second), %d sweeps x %d points, %.2f to %.2f m in steps of %.1f mm, %d sweeps/s"
          % (len(frames), span, (len(frames) - 1) / span if span else 0, h["sweeps"], h["points"], r[0], r[-1],
             (r[1] - r[0]) * 1000, h["rate"]))
    coherent = np.abs(cube.mean(axis=1))                    # frames x points
    profile = coherent.mean(axis=0)
    noise = floor_of(profile)
    print("noise floor %.0f (the quietest fifth of the profile)" % noise)
    for amp, dist in peaks(profile, r, 2.5 * noise, near=a.near):
        i = int(np.argmin(np.abs(r - dist)))
        print("  reflection at %.3f m, amplitude %.0f (%.0f x the floor), steady to %.1f %% over the capture"
              % (dist, amp, amp / noise, 100 * coherent[:, i].std() / amp))
    if a.png:
        picture(cube, heads, r, a.png, a.near)
        print("wrote", a.png)


def picture(cube, heads, r, path, near):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    h = heads[0]
    coherent = np.abs(cube.mean(axis=1))
    profile = coherent.mean(axis=0)
    t = np.array([(x["t_us"] - h["t_us"]) % 2**32 for x in heads]) / 1e6
    fig, ax = plt.subplots(2, 2, figsize=(13, 8))
    ax[0, 0].plot(r, np.abs(cube).mean(axis=(0, 1)), color="0.7", lw=1, label="mean of |sweep|")
    ax[0, 0].plot(r, profile, color="C0", lw=1.5, label="sweeps added coherently")
    for amp, dist in peaks(profile, r, 2.5 * floor_of(profile), near=near):
        ax[0, 0].annotate("%.2f m" % dist, (dist, amp), textcoords="offset points", xytext=(0, 5), ha="center", fontsize=8)
    ax[0, 0].set(title="Amplitude against range", xlabel="m", ylabel="amplitude", yscale="log")
    ax[0, 0].legend(fontsize=8)
    ax[0, 1].imshow(20 * np.log10(coherent + 1), aspect="auto", origin="lower",
                    extent=[r[0], r[-1], 0, t[-1] if len(t) > 1 else 1], cmap="viridis")
    ax[0, 1].set(title="Range against time (dB)", xlabel="m", ylabel="s")
    dop = np.mean([doppler(f) for f in cube], axis=0)
    vmax = WAVELENGTH_M * h["rate"] / 4 if h["rate"] else 1
    ax[1, 0].imshow(20 * np.log10(dop + 1), aspect="auto", origin="lower", extent=[r[0], r[-1], -vmax, vmax], cmap="magma")
    ax[1, 0].set(title="Range-Doppler (dB, the still part removed)", xlabel="m", ylabel="m/s" if h["rate"] else "bins")
    cand = peaks(profile, r, 0, count=1, near=near)
    i = int(np.argmin(np.abs(r - cand[0][1]))) if cand else int(np.argmax(profile))
    phase = np.unwrap(np.angle(cube.mean(axis=1)[:, i]))
    ax[1, 1].plot(t, (phase - phase[0]) * WAVELENGTH_M / (4 * np.pi) * 1000, color="C3")
    ax[1, 1].set(title="Movement of the reflection at %.2f m, from its phase" % r[i], xlabel="s", ylabel="mm")
    for x in ax.flat:
        x.grid(alpha=0.3)
    fig.tight_layout()
    fig.savefig(path, dpi=110)


def live(src, a):
    import matplotlib.pyplot as plt
    plt.ion()
    fig, ax = plt.subplots(2, 2, figsize=(13, 8))
    h, iq = src.frame()
    r = ranges(h)
    vmax = WAVELENGTH_M * h["rate"] / 4 if h["rate"] else 1
    water = np.zeros((120, h["points"]), np.float32)
    phases = []
    line, = ax[0, 0].plot(r, np.abs(iq.mean(axis=0)))
    ax[0, 0].set(title="Amplitude against range", xlabel="m", yscale="log", ylim=(10, 40000))
    wim = ax[0, 1].imshow(water, aspect="auto", origin="lower", extent=[r[0], r[-1], 0, 120], vmin=20, vmax=90, cmap="viridis")
    ax[0, 1].set(title="Range against time (dB)", xlabel="m", ylabel="frames")
    dim = ax[1, 0].imshow(doppler(iq), aspect="auto", origin="lower", extent=[r[0], r[-1], -vmax, vmax], vmin=20, vmax=80, cmap="magma")
    ax[1, 0].set(title="Range-Doppler (dB)", xlabel="m", ylabel="m/s")
    pline, = ax[1, 1].plot([], [], color="C3")
    ax[1, 1].set(title="Movement of the strongest reflection (mm)", xlabel="frames")
    fig.tight_layout()
    try:
        while plt.fignum_exists(fig.number):
            h, iq = src.frame()
            m = iq.mean(axis=0)
            amp = np.abs(m)
            line.set_ydata(amp)
            water = np.roll(water, -1, axis=0)
            water[-1] = 20 * np.log10(amp + 1)
            wim.set_data(water)
            dim.set_data(20 * np.log10(doppler(iq) + 1))
            i = int(np.argmax(np.where(r >= a.near, amp, 0)))
            phases = (phases + [np.angle(m[i])])[-200:]
            mm = (np.unwrap(phases) - phases[0]) * WAVELENGTH_M / (4 * np.pi) * 1000
            pline.set_data(np.arange(len(mm)), mm)
            ax[1, 1].relim()
            ax[1, 1].autoscale_view()
            ax[1, 1].set_title("Movement of the reflection at %.2f m (mm)" % r[i])
            fig.canvas.draw_idle()
            fig.canvas.flush_events()
    except (EOFError, KeyboardInterrupt):
        pass


if __name__ == "__main__":
    main()
