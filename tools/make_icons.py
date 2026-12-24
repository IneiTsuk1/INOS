#!/usr/bin/env python3
"""Make the desktop's icons.

    python3 make_icons.py OUTDIR

writes NAME-16.bmp, NAME-32.bmp and NAME-48.bmp for each icon: 32-bit BMPs with an alpha
channel, as make_pictures.py makes. Each icon is a list of shapes on a square
of 16 x 16 units, so every size comes from one drawing. Everything is drawn
with maths, so the icons are our own and free to use.
"""
import math
import os
import struct
import sys

WHITE, INK, FROST = (255, 255, 255), (16, 24, 39), (237, 242, 250)
BLUE, VIOLET, ICE, MINT = (71, 139, 222), (136, 118, 217), (169, 221, 245), (113, 214, 189)
STEEL, NIGHT, DEEP = (143, 163, 194), (45, 60, 92), (47, 104, 190)
CORAL, ROSE = (229, 72, 77), (240, 128, 150)
# From the top of the icon to the bottom.
SKY, DUSK, DARK, PAPER = (ICE, BLUE), (BLUE, VIOLET), (NIGHT, INK), (WHITE, (214, 225, 242))
SEA, WARM = (MINT, BLUE), (ROSE, CORAL)


def box(x, y, w, h, colour, corner=0.0):
    """A rectangle, with round corners."""
    def inside(px, py):
        dx = max(x + corner - px, px - (x + w - corner), 0)
        dy = max(y + corner - py, py - (y + h - corner), 0)
        return x <= px <= x + w and y <= py <= y + h and math.hypot(dx, dy) <= max(corner, 1e-6)
    return inside, colour


def disc(cx, cy, r, colour, hole=0.0):
    return (lambda px, py: hole <= math.hypot(px - cx, py - cy) <= r), colour


def line(x0, y0, x1, y1, width, colour):
    """With round ends."""
    def inside(px, py):
        dx, dy = x1 - x0, y1 - y0
        t = ((px - x0) * dx + (py - y0) * dy) / (dx * dx + dy * dy)
        t = max(0, min(1, t))
        return math.hypot(px - x0 - t * dx, py - y0 - t * dy) <= width / 2
    return inside, colour


def arc(cx, cy, r, width, start, end, colour):
    """Part of a ring, clockwise from `start` to `end` degrees; 0 is up."""
    def inside(px, py):
        angle = math.degrees(math.atan2(px - cx, cy - py)) % 360
        return abs(math.hypot(px - cx, py - cy) - r) <= width / 2 and start <= angle <= end
    return inside, colour


def polygon(points, colour):
    def inside(px, py):
        odd = False
        for (x0, y0), (x1, y1) in zip(points, points[1:] + points[:1]):
            if (y0 > py) != (y1 > py) and px < x0 + (py - y0) * (x1 - x0) / (y1 - y0):
                odd = not odd
        return odd
    return inside, colour


def tile(colour):
    """What most icons stand on."""
    return box(0.5, 0.5, 15, 15, colour, 3.8)


BELL = [box(4, 3.4, 8, 8.4, ICE, 4), box(4, 7, 8, 4.8, ICE), box(2.6, 10.6, 10.8, 1.7, ICE, 0.8), disc(8, 13.4, 1.3, ICE),
        disc(8, 2.9, 1, ICE)]
SPEAKER = [box(1.6, 5.8, 4, 4.4, ICE, 0.8), polygon([(4, 7.9), (8.4, 2.8), (8.4, 13.2)], ICE)]

# A colour may be a pair: a gradient, from the top of the icon to the bottom.
# Later shapes are on top.
ICONS = {
    # The logo: a wave.
    "inos": [arc(4.6, 9, 3.3, 2.7, 270, 360, SKY), arc(4.6, 9, 3.3, 2.7, 0, 90, SKY),
             arc(11.2, 7.6, 3.3, 2.7, 90, 270, DUSK), disc(1.3, 9.4, 1.35, BLUE), disc(14.5, 7.2, 1.35, VIOLET)],
    "apps": [tile(DUSK)] + [disc(4.4 + 3.6 * i, 4.4 + 3.6 * j, 1.15, WHITE) for i in range(3) for j in range(3)],
    "search": [disc(6.8, 6.8, 4.9, ICE, 3.3), line(10.6, 10.6, 13.8, 13.8, 1.9, ICE)],
    # Any program without an icon of its own: a window.
    "program": [tile(PAPER), box(0.5, 0.5, 15, 15, STEEL, 3.8), box(1.2, 1.2, 13.6, 13.6, PAPER, 3.2),
                box(3, 5.5, 10, 7, SKY, 1), disc(3.8, 3.5, 0.75, CORAL), line(6.5, 3.5, 12, 3.5, 0.9, STEEL)],
    "terminal": [tile(STEEL), box(1, 1, 14, 14, DARK, 3.4), line(4, 5, 7, 8, 1.4, ICE), line(7, 8, 4, 11, 1.4, ICE),
                 line(8.6, 11, 12, 11, 1.4, WHITE)],
    "clock": [tile(DUSK), disc(8, 8, 5.4, WHITE), line(8, 8, 8, 4.8, 1.2, INK), line(8, 8, 10.4, 9.3, 1.2, CORAL)],
    "sketch": [tile(PAPER), line(3.5, 12, 6, 9.6, 1.3, VIOLET), line(6, 9.6, 8, 12, 1.3, VIOLET),
               line(8, 12, 11, 11.5, 1.3, VIOLET), line(8.2, 8.2, 12, 3.4, 2.7, BLUE), line(7.2, 9.5, 7.6, 9, 1.3, INK)],
    "bounce": [tile(DARK), disc(6, 9.7, 3.3, SKY), disc(11, 5.3, 2.4, VIOLET), disc(11.7, 11.4, 1.5, MINT)],
    "picture": [tile(SKY), disc(11, 5, 1.7, WHITE), polygon([(1.4, 13.6), (6, 6), (10.4, 13.6)], DEEP),
                polygon([(6.4, 13.6), (10.6, 8.6), (14.6, 13.6)], VIOLET), box(2.6, 13, 10.8, 2.4, VIOLET, 0.8)],
    "widgets": [tile(DARK), box(3, 3, 4.4, 4.4, BLUE, 1.2), box(8.6, 3, 4.4, 4.4, MINT, 1.2),
                box(3, 8.6, 4.4, 4.4, VIOLET, 1.2), box(8.6, 8.6, 4.4, 4.4, ICE, 1.2)],
    "logout": [tile(DUSK), box(3, 3.5, 4, 9, WHITE, 1), line(6, 8, 12.4, 8, 1.5, WHITE),
               line(10, 5.6, 12.5, 8, 1.5, WHITE), line(10, 10.4, 12.5, 8, 1.5, WHITE), box(5.4, 5, 1.6, 6, VIOLET)],
    "restart": [tile(SEA), arc(8, 8.4, 3.9, 1.6, 60, 360, WHITE), polygon([(7.8, 2), (11.8, 4.5), (7.8, 7)], WHITE)],
    "settings": [tile(STEEL), box(1, 1, 14, 14, DARK, 3.4), line(3.6, 5, 12.4, 5, 1.1, STEEL), line(3.6, 8, 12.4, 8, 1.1, STEEL),
                 line(3.6, 11, 12.4, 11, 1.1, STEEL), disc(10, 5, 1.6, BLUE), disc(5.8, 8, 1.6, MINT), disc(9, 11, 1.6, VIOLET)],
    # Without a tile: for the bar and quick settings.
    "bell": BELL,
    "quiet": BELL + [line(2.4, 2.4, 13.6, 13.6, 3, INK), line(2.4, 2.4, 13.6, 13.6, 1.3, ROSE)],
    "sound": SPEAKER + [arc(8, 8, 3.2, 1.2, 45, 135, ICE), arc(8, 8, 6, 1.2, 45, 135, ICE)],
    "sound-off": SPEAKER + [line(10.6, 6, 14.4, 10, 1.3, ROSE), line(14.4, 6, 10.6, 10, 1.3, ROSE)],
    "network": [arc(8, 8, 6.4, 1.2, 0, 360, ICE), line(1.6, 8, 14.4, 8, 1.1, ICE), line(8, 1.6, 8, 14.4, 1.1, ICE),
                arc(1.8, 8, 7.6, 1.1, 55, 125, ICE), arc(14.2, 8, 7.6, 1.1, 235, 305, ICE)],
    "moon": [(lambda x, y: math.hypot(x - 7.4, y - 8.4) <= 5.8 and math.hypot(x - 10.4, y - 5.8) > 5, ICE)],
    "motion": [disc(11, 8, 3.6, ICE), line(1.6, 5.2, 6, 5.2, 1.2, STEEL), line(0.9, 8, 5, 8, 1.2, STEEL),
               line(1.6, 10.8, 6, 10.8, 1.2, STEEL)],
    "power": [tile(WARM), arc(8, 8.6, 4, 1.6, 38, 322, WHITE), line(8, 3.2, 8, 7.8, 1.6, WHITE)],
}


def draw(shapes, size):
    """Rows of (red, green, blue, alpha), each the mean of 5 x 5 points."""
    fine = 5
    rows = []
    for y in range(size):
        row = []
        for x in range(size):
            total, covered = [0, 0, 0], 0
            for i in range(fine * fine):
                px = (x + (i % fine + 0.5) / fine) * 16 / size
                py = (y + (i // fine + 0.5) / fine) * 16 / size
                for inside, colour in reversed(shapes):
                    if inside(px, py):
                        if isinstance(colour[0], tuple):
                            colour = [a + (b - a) * py / 16 for a, b in zip(*colour)]
                        total = [t + c for t, c in zip(total, colour)]
                        covered += 1
                        break
            row.append(tuple(int(t / max(covered, 1)) for t in total) + (covered * 255 // (fine * fine),))
        rows.append(row)
    return rows


def write_bmp(path, rows):
    size = len(rows)
    data = b"".join(bytes((b, g, r, a)) for row in reversed(rows) for r, g, b, a in row)
    info = struct.pack("<IiiHHIIiiII", 108, size, size, 1, 32, 3, len(data), 2835, 2835, 0, 0)
    info += struct.pack("<IIII", 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000)
    info += b"sRGB"[::-1] + b"\0" * 48
    with open(path, "wb") as f:
        f.write(struct.pack("<2sIHHI", b"BM", 14 + len(info) + len(data), 0, 0, 14 + len(info)) + info + data)


def main():
    for name, shapes in ICONS.items():
        for size in (16, 32, 48):
            write_bmp(os.path.join(sys.argv[1], "%s-%d.bmp" % (name, size)), draw(shapes, size))


if __name__ == "__main__":
    main()
