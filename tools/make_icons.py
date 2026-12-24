#!/usr/bin/env python3
"""Make the desktop's icons.

    python3 make_icons.py OUTDIR

writes NAME-16.bmp and NAME-32.bmp for each icon: 32-bit BMPs with an alpha
channel, as make_pictures.py makes. Each icon is a list of shapes on a square
of 16 x 16 units, so both sizes come from one drawing. Everything is drawn
with maths, so the icons are our own and free to use.
"""
import math
import os
import struct
import sys

WHITE, INK = (255, 255, 255), (30, 41, 59)
SLATE, GREY, PALE = (71, 85, 105), (148, 163, 184), (226, 232, 240)
BLUE, NAVY = (37, 99, 235), (30, 58, 138)
RED, AMBER, GREEN = (239, 68, 68), (245, 158, 11), (34, 197, 94)
PINK, VIOLET = (236, 72, 153), (124, 58, 237)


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


# Later shapes are on top.
ICONS = {
    # Any program without an icon of its own: a window.
    "program": [box(1, 2, 14, 12, SLATE, 1.5), box(2, 5, 12, 8, PALE, 0.5), disc(3.2, 3.5, 0.7, WHITE)],
    "terminal": [box(1, 2, 14, 12, GREY, 1.5), box(2, 3, 12, 10, NAVY, 0.8),
                 line(4, 5.5, 6.5, 8, 1.3, WHITE), line(6.5, 8, 4, 10.5, 1.3, WHITE), line(8, 10.7, 11.5, 10.7, 1.3, WHITE)],
    "clock": [disc(8, 8, 7, SLATE), disc(8, 8, 5.6, WHITE), line(8, 8, 8, 4.3, 1.3, INK), line(8, 8, 10.7, 9.4, 1.3, RED)],
    "sketch": [box(1.5, 2.5, 11, 12, WHITE, 1), box(1.5, 13, 11, 1.5, GREY, 0.7),
               line(3.5, 11, 6, 9, 1.2, BLUE), line(6, 9, 7.5, 11, 1.2, BLUE),
               line(9, 9, 13.6, 2.6, 2.6, AMBER), line(8.2, 10.1, 8.4, 9.8, 1.2, INK)],
    "bounce": [disc(5.5, 10, 4.5, BLUE), disc(11, 5, 3.8, PINK), disc(12.3, 12.3, 2.3, AMBER), disc(4, 8.5, 1.1, WHITE)],
    "picture": [box(1, 2, 14, 12, PALE, 1), box(2, 3, 12, 10, AMBER, 0.3), disc(10.5, 6, 1.8, WHITE),
                polygon([(2, 13), (6, 6.5), (10, 13)], VIOLET), polygon([(7, 13), (10.5, 9), (14, 13)], NAVY)],
    "widgets": [box(1, 1, 6.3, 6.3, BLUE, 1.2), box(8.7, 1, 6.3, 6.3, GREEN, 1.2),
                box(1, 8.7, 6.3, 6.3, AMBER, 1.2), box(8.7, 8.7, 6.3, 6.3, PINK, 1.2)],
    "logout": [box(2, 2, 7, 12, GREY, 1), line(6, 8, 13.5, 8, 1.7, BLUE), line(10.8, 5.2, 13.7, 8, 1.7, BLUE),
               line(10.8, 10.8, 13.7, 8, 1.7, BLUE)],
    "restart": [arc(8, 8.3, 5, 1.9, 60, 360, GREEN), polygon([(7.6, 0.4), (12.6, 3.4), (7.6, 6.6)], GREEN)],
    "power": [arc(8, 8.6, 5.2, 1.9, 35, 325, RED), line(8, 2.2, 8, 8, 1.9, RED)],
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
                        total = [t + c for t, c in zip(total, colour)]
                        covered += 1
                        break
            row.append(tuple(t // max(covered, 1) for t in total) + (covered * 255 // (fine * fine),))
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
        for size in (16, 32):
            write_bmp(os.path.join(sys.argv[1], "%s-%d.bmp" % (name, size)), draw(shapes, size))


if __name__ == "__main__":
    main()
