#!/usr/bin/env python3
"""Generate a clean 48 kHz 16-bit stereo startup chime WAV file for EagleOS."""
import math
import os
import struct
import sys

def generate(out_path: str) -> None:
    rate = 48000
    n_frames = int(rate * 1.15)
    freqs = (523.25, 659.25, 783.99, 1174.66)
    starts = (0.00, 0.11, 0.22, 0.34)

    pcm = bytearray(n_frames * 4)
    for i in range(n_frames):
        sec = i / rate
        mix = 0.0
        for f, st in zip(freqs, starts):
            dt = sec - st
            if dt < 0.0:
                continue
            att = (dt / 0.015) if dt < 0.015 else 1.0
            dec = math.exp(-dt * 4.2)
            w = math.sin(2.0 * math.pi * f * dt) + 0.22 * math.sin(4.0 * math.pi * f * dt)
            mix += w * att * dec
        mix = max(-1.8, min(1.8, mix))
        val = int(mix * 8500.0)
        struct.pack_into("<hh", pcm, i * 4, val, val)

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    data_sz = len(pcm)
    with open(out_path, "wb") as fp:
        fp.write(struct.pack("<4sI4s", b"RIFF", 36 + data_sz, b"WAVE"))
        fp.write(struct.pack("<4sIHHIIHH", b"fmt ", 16, 1, 2, rate, rate * 4, 4, 16))
        fp.write(struct.pack("<4sI", b"data", data_sz))
        fp.write(pcm)

if __name__ == "__main__":
    dst = sys.argv[1] if len(sys.argv) > 1 else "diskfs/chime.wav"
    generate(dst)
    print(f"Generated {dst}")
