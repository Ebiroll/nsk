#!/usr/bin/env python3
"""Make the microphone and camera inputs for the ESP32-S31 emulator tests.

s31media.py tone OUT.wav             1 kHz, amplitude 8000, 16 kHz
s31media.py ramp OUT.uyvy            640x480 luma ramp, 16 to 235 over the
                                     columns that the panel shows
s31media.py words OUT.wav GAP IN...  join 16 kHz mono files with GAP ms of
                                     near-silence before, between and after

WAV output is stereo, as on the I2S bus. Only the left slot carries the
microphone. The right one holds a constant to expose a slot mix-up.
"""
import math
import random
import struct
import sys
import wave


def write(path, samples):
    with wave.open(path, "wb") as out:
        out.setparams((2, 2, 16000, 0, "NONE", ""))
        out.writeframes(b"".join(struct.pack("<2h", s, 100) for s in samples))


def main():
    kind, path, *rest = sys.argv[1:]
    if kind == "tone":
        write(path, [round(8000 * math.sin(math.pi * i / 8)) for i in range(160000)])
    elif kind == "ramp":
        # The panel shows columns 80 to 559.
        luma = [min(235, max(16, 16 + (x - 80) * 220 // 480)) for x in range(640)]
        row = b"".join(bytes((128, luma[x], 128, luma[x + 1])) for x in range(0, 640, 2))
        with open(path, "wb") as out:
            out.write(row * 480)
    elif kind == "words":
        noise = random.Random(1)
        gap = lambda: [noise.randint(-8, 8) for _ in range(int(rest[0]) * 16)]
        samples = gap()
        for name in rest[1:]:
            with wave.open(name, "rb") as word:
                assert word.getparams()[:3] == (1, 2, 16000), name
                data = word.readframes(word.getnframes())
            samples += struct.unpack(f"<{len(data) // 2}h", data)
            samples += gap()
        write(path, samples)
    else:
        sys.exit(__doc__)


main()
