#!/usr/bin/env python3
"""Write a short test sound: a sine tone as a 16-bit PCM WAV file.

    tools/make_wav.py OUT.wav [HZ [SECONDS [RATE [CHANNELS]]]]

Defaults: a 440 Hz tone, 0.5 s, 44100 samples per second, stereo.
Python's standard library only."""
import math, struct, sys, wave

out = sys.argv[1]
hz = float(sys.argv[2]) if len(sys.argv) > 2 else 440.0
seconds = float(sys.argv[3]) if len(sys.argv) > 3 else 0.5
rate = int(sys.argv[4]) if len(sys.argv) > 4 else 44100
channels = int(sys.argv[5]) if len(sys.argv) > 5 else 2

frames = bytearray()
for i in range(int(rate * seconds)):
    sample = int(12000 * math.sin(2 * math.pi * hz * i / rate))
    frames += struct.pack("<h", sample) * channels
with wave.open(out, "wb") as w:
    w.setnchannels(channels)
    w.setsampwidth(2)
    w.setframerate(rate)
    w.writeframes(bytes(frames))
