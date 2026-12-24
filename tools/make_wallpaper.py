#!/usr/bin/env python3
"""Make the desktop's wallpaper: an aurora over mountains and a lake.

    python3 make_wallpaper.py OUT.bmp [WIDTH HEIGHT]

1280 x 800 unless told otherwise, as a 24-bit BMP. Everything is drawn with
maths, so the picture is our own and free to use.
"""
import math
import random
import struct
import sys

SHORE = 0.735                       # how far down the lake starts
SKY = [(0.0, (12, 28, 66)), (0.3, (26, 72, 138)), (0.55, (71, 122, 205)), (0.75, (150, 140, 222)),
       (0.9, (232, 172, 220)), (1.0, (252, 214, 214))]
BLUE, ICE, VIOLET, MINT = (71, 139, 222), (169, 221, 245), (136, 118, 217), (113, 214, 189)


def mix(a, b, t):
    return (a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t)


def along(stops, t):
    for (t0, a), (t1, b) in zip(stops, stops[1:]):
        if t <= t1:
            return mix(a, b, (t - t0) / (t1 - t0))
    return stops[-1][1]


def smooth(low, high, v):
    t = max(0.0, min(1.0, (v - low) / (high - low)))
    return t * t * (3 - 2 * t)


class Noise:
    """Smooth random values, in one direction: 0 to 1."""

    def __init__(self, seed):
        source = random.Random(seed)
        self.values = [source.random() for _ in range(512)]

    def at(self, x):
        i = math.floor(x)
        t = x - i
        t = t * t * (3 - 2 * t)
        return self.values[i % 512] * (1 - t) + self.values[(i + 1) % 512] * t

    def rough(self, x, octaves):
        """Several of them, each finer and weaker than the one before."""
        total, size, weight = 0.0, 0.5, 0.0
        for _ in range(octaves):
            total += self.at(x) * size
            weight += size
            x, size = x * 2.03 + 17.1, size * 0.52
        return total / weight


class Rock:
    """The surface of a mountain: ridges and gullies, in two directions."""

    def __init__(self, seed):
        source = random.Random(seed)
        self.values = [source.random() for _ in range(4096)]

    def at(self, x, y):
        i, j = math.floor(x), math.floor(y)
        s, t = x - i, y - j
        s, t = s * s * (3 - 2 * s), t * t * (3 - 2 * t)
        v, a, b = self.values, i + 57 * j, i + 57 * j + 57
        top = v[a % 4096] * (1 - s) + v[(a + 1) % 4096] * s
        return top * (1 - t) + (v[b % 4096] * (1 - s) + v[(b + 1) % 4096] * s) * t

    def height(self, x, y):
        total, size = 0.0, 0.5
        for _ in range(5):
            total += (1 - abs(2 * self.at(x, y) - 1)) * size        # sharp ridges
            x, y, size = x * 1.93 + 0.35 * y + 5.3, y * 2.07 - 0.35 * x + 1.7, size * 0.55
        return total


# Curtains of light: where the foot of one is at the left edge, how it leans,
# how wide it is, how bright, its colour below and above.
CURTAINS = [(0.05, 0.42, 0.10, 0.75, MINT, BLUE), (0.24, 0.50, 0.13, 0.95, ICE, BLUE),
            (0.47, 0.58, 0.12, 0.90, ICE, VIOLET), (0.70, 0.62, 0.15, 0.80, (236, 190, 240), VIOLET),
            (0.95, 0.60, 0.12, 0.60, (240, 190, 230), VIOLET)]

# Ridges from the back: height at the left, in the middle and at the right (of
# the picture), how rough, and their colours in the shade and in the light.
RIDGES = [(0.10, 0.035, 0.085, 0.035, (120, 124, 190), (196, 180, 226)),
          (0.17, 0.020, 0.115, 0.070, (58, 78, 138), (164, 178, 222)),
          (0.245, -0.03, 0.055, 0.090, (24, 40, 84), (206, 218, 242))]


def draw_sky(width, height, shore):
    waves, rays = Noise(3), Noise(8)
    rows = []
    for y in range(shore):
        t = y / shore
        base = along(SKY, t)
        fade = smooth(0.0, 0.12, t) * (1 - smooth(0.62, 0.98, t))
        row = []
        for x in range(width):
            u = x / width
            c = base
            for i, (foot, lean, wide, bright, low, high) in enumerate(CURTAINS):
                # The further up, the further right; and it sways.
                off = u - foot - lean * (0.75 - t) + 0.10 * (waves.at(t * 2.3 + i * 9.7) - 0.5)
                if off < -wide or off > 2.6 * wide:
                    continue
                shape = 1 - off / (-wide) if off < 0 else (1 - off / (2.6 * wide)) ** 2      # sharp on the left
                ray = 0.55 + 0.45 * rays.at((u - lean * (0.75 - t)) * 46 + i * 31)
                c = mix(c, mix(high, low, smooth(0.1, 0.65, t)), min(0.85, shape * ray * bright * fade))
            row.append(c)
        rows.append(row)
    stars = random.Random(5)
    for _ in range(width * height // 2600):
        x, y, light = stars.randrange(width), int(stars.random() ** 1.8 * shore * 0.55), stars.random() ** 3
        rows[y][x] = mix(rows[y][x], (255, 255, 255), 0.15 + 0.7 * light)
    return rows


def draw_mountains(rows, width, height, shore):
    for i, (left, middle, right, rough, shade, light) in enumerate(RIDGES):
        shape, rock = Noise(20 + i), Rock(40 + i)
        tops = []
        for x in range(width):
            u = x / width
            valley = left + (middle - left) * smooth(0.0, 0.62, u) if u < 0.62 else \
                middle + (right - middle) * smooth(0.62, 1.0, u)
            peaks = 1 - abs(2 * shape.rough(u * (5 + 2 * i), 7) - 1)        # sharp at the top
            tops.append(shore - height * (valley + rough * (peaks * 1.9 - 1.1)))
        scale = 34.0 / width                    # how large its gullies are
        for y in range(max(0, int(min(tops))), shore):
            before = None
            for x in range(width):
                top = tops[x]
                if y + 1 <= top:
                    before = None
                    continue
                # The gullies lean away from the peak above them.
                deep = y - top
                here = rock.height(x * scale, y * scale * 0.55 + top * scale * 0.5)
                slope = 0.0 if before is None else (here - before) * 0.9 / scale
                before = here
                lit = smooth(-1.1, 1.2, slope)            # the light comes from the right
                snow = smooth(0.09, 0.21, (shore - y) / height + (here - 0.55) * 0.20 - 0.35 * deep / height)
                c = mix(mix(shade, (0, 0, 0), 0.28 * (1 - lit)), mix(shade, light, 0.30 + 0.62 * lit), snow)
                c = mix(c, (96, 116, 180), 0.22 * lit * (1 - snow))
                c = mix(c, (150, 134, 200), 0.38 * (deep / max(1.0, shore - top)) ** 3)      # haze over the water
                rows[y][x] = mix(rows[y][x], c, min(1.0, y + 1 - top))


def draw_lake(rows, width, height, shore):
    ripples, drift = Noise(60), Noise(61)
    for y in range(shore, height):
        t = (y - shore) / (height - shore)
        up = shore - 1 - int((y - shore) * 1.75)
        sway = (ripples.at(y * 0.55) - 0.5) * (2 + 16 * t)
        row = []
        for x in range(width):
            wave = drift.at(x / width * 9 + y * 0.21)
            from_x = min(width - 1, max(0, int(x + sway * (0.4 + wave))))
            from_y = min(shore - 1, max(0, up + int((wave - 0.5) * 14 * t)))
            c = mix(rows[from_y][from_x], (16, 30, 68), 0.26 + 0.42 * t)
            row.append(mix(c, (190, 190, 236), 0.10 * smooth(0.72, 1.0, ripples.at(y * 0.9 + wave * 2.0))))
        rows.append(row)
    for x in range(width):                      # a line of light where the water meets the land
        rows[shore][x] = mix(rows[shore][x], (214, 206, 240), 0.45)


def main():
    path = sys.argv[1]
    width, height = (int(sys.argv[2]), int(sys.argv[3])) if len(sys.argv) > 3 else (1280, 800)
    shore = int(height * SHORE)
    rows = draw_sky(width, height, shore)
    draw_mountains(rows, width, height, shore)
    draw_lake(rows, width, height, shore)
    grain = random.Random(7)                    # hides the steps between nearly equal colours
    data = bytearray()
    for row in reversed(rows):
        for r, g, b in row:
            n = grain.random()
            data += bytes((min(255, int(b + n)), min(255, int(g + n)), min(255, int(r + n))))
        data += b"\0" * (-3 * width % 4)
    info = struct.pack("<IiiHHIIiiII", 40, width, height, 1, 24, 0, len(data), 2835, 2835, 0, 0)
    with open(path, "wb") as f:
        f.write(struct.pack("<2sIHHI", b"BM", 54 + len(data), 0, 0, 54) + info + data)


if __name__ == "__main__":
    main()
