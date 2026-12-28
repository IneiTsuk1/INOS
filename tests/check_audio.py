#!/usr/bin/env python3
"""Check what the sound card played in make test: QEMU's wav audio
backend wrote it to a file. Each tone the self-test played must be in
there: a stretch of loud sound whose zero crossings give its pitch. HZ+HZ
are two tones that were heard at once.

    tests/check_audio.py FILE.wav HZ|HZ+HZ...

Python's standard library only."""
import math, struct, sys, wave


def left_channel(path):
    with wave.open(path) as w:
        rate, channels, width = w.getframerate(), w.getnchannels(), w.getsampwidth()
        data = w.readframes(w.getnframes())
    if width != 2:
        sys.exit("check_audio: %s: %d-byte samples, expected 2" % (path, width))
    left = struct.unpack("<%dh" % (len(data) // 2), data)[::channels]
    return left, rate


def tones(left, rate):
    """The tones, as (seconds, Hz): the sound is cut into 20 ms pieces, each
    piece's pitch is counted from its zero crossings, and pieces in a row with
    the same pitch make one tone."""
    piece = rate // 50
    found = []                                   # [pieces, sum of Hz]
    for i in range(0, len(left) - piece + 1, piece):
        p = left[i:i + piece]
        hz = None
        if max(abs(v) for v in p) > 1000:
            crossings = sum(1 for j in range(1, piece) if (p[j - 1] < 0) != (p[j] < 0))
            hz = crossings / 2 * 50
        if hz is None:
            found.append(None)
        elif found and found[-1] and abs(found[-1][1] / found[-1][0] - hz) < hz * 0.08:
            found[-1] = [found[-1][0] + 1, found[-1][1] + hz]
        else:
            found.append([1, hz])
    return [(n / 50, total / n) for n, total in (f for f in found if f) if n >= 5]   # 100 ms or more


def level(samples, rate, hz):
    """How loud that tone is in there (Goertzel): its amplitude."""
    c = 2 * math.cos(2 * math.pi * hz / rate)
    a = b = 0.0
    for v in samples:
        a, b = v + c * a - b, a
    return 2 * math.sqrt(max(a * a + b * b - c * a * b, 0)) / len(samples)


def together(left, rate, pair):
    """The seconds in which those tones, and hardly anything else, sound at once."""
    piece, count = rate // 20, 0                 # 50 ms: whole periods of any 20 Hz step
    for i in range(0, len(left) - piece + 1, piece):
        p = left[i:i + piece]
        if max(p) < 1000:
            continue
        loud = [level(p, rate, hz) for hz in pair]
        power = sum(v * v for v in p) / piece
        count += min(loud) > 1000 and sum(a * a / 2 for a in loud) > 0.9 * power
    return count / 20


def main():
    path = sys.argv[1]
    wanted = [float(a) for a in sys.argv[2:] if "+" not in a]
    pairs = [[float(hz) for hz in a.split("+")] for a in sys.argv[2:] if "+" in a]
    left, rate = left_channel(path)
    found = tones(left, rate)
    for seconds, hz in found:
        print("check_audio: a %.2f s tone at %.0f Hz" % (seconds, hz))
    missing = [w for w in wanted if not any(abs(hz - w) < w * 0.03 for _, hz in found)]
    if missing:
        sys.exit("check_audio: FAILED: no tone at %s Hz" % ", ".join("%g" % m for m in missing))
    for pair in pairs:
        seconds = together(left, rate, pair)
        print("check_audio: %s Hz at once for %.2f s" % (" and ".join("%g" % hz for hz in pair), seconds))
        if seconds < 0.2:
            sys.exit("check_audio: FAILED: they were not mixed")
    print("check_audio: ok")


if __name__ == "__main__":
    main()
