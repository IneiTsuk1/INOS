#!/usr/bin/env python3
"""Check what the sound card played in make test: QEMU's wav audio
backend wrote it to a file. Each tone the self-test played must be in
there: a stretch of loud sound whose zero crossings give its pitch.

    tests/check_audio.py FILE.wav HZ...

Python's standard library only."""
import struct, sys, wave


def tones(path):
    """The tones in the left channel, as (seconds, Hz): the sound is cut
    into 20 ms pieces, each piece's pitch is counted from its zero
    crossings, and pieces in a row with the same pitch make one tone."""
    with wave.open(path) as w:
        rate, channels, width = w.getframerate(), w.getnchannels(), w.getsampwidth()
        data = w.readframes(w.getnframes())
    if width != 2:
        sys.exit("check_audio: %s: %d-byte samples, expected 2" % (path, width))
    left = struct.unpack("<%dh" % (len(data) // 2), data)[::channels]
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


def main():
    path, wanted = sys.argv[1], [float(a) for a in sys.argv[2:]]
    found = tones(path)
    for seconds, hz in found:
        print("check_audio: a %.2f s tone at %.0f Hz" % (seconds, hz))
    missing = [w for w in wanted if not any(abs(hz - w) < w * 0.03 for _, hz in found)]
    if missing:
        sys.exit("check_audio: FAILED: no tone at %s Hz" % ", ".join("%g" % m for m in missing))
    print("check_audio: ok")


if __name__ == "__main__":
    main()
