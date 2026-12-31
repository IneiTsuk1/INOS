#!/usr/bin/env python3
"""Make the desktop's icons.

    python3 make_icons.py OUTDIR

writes NAME-16.bmp, NAME-32.bmp and NAME-48.bmp for each icon: 32-bit BMPs with an alpha
channel, as make_pictures.py makes. `--app NAME FILE` writes one icon of 96 x 96
for an app (docs/apps.md). Each icon is a list of shapes on a square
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


def on_tile(colour, shapes):
    """A tile with these shapes on it, in white and somewhat smaller."""
    def smaller(inside):
        return lambda x, y: inside((x - 8) / 0.68 + 8, (y - 8) / 0.68 + 8)
    return [tile(colour)] + [(smaller(inside), WHITE) for inside, _ in shapes]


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
    "picture": [tile(SKY), disc(11, 5, 1.7, WHITE), polygon([(1.4, 13.6), (6, 6), (10.4, 13.6)], DEEP),
                polygon([(6.4, 13.6), (10.6, 8.6), (14.6, 13.6)], VIOLET), box(2.6, 13, 10.8, 2.4, VIOLET, 0.8)],
    "logout": [tile(DUSK), box(3, 3.5, 4, 9, WHITE, 1), line(6, 8, 12.4, 8, 1.5, WHITE),
               line(10, 5.6, 12.5, 8, 1.5, WHITE), line(10, 10.4, 12.5, 8, 1.5, WHITE), box(5.4, 5, 1.6, 6, VIOLET)],
    "restart": [tile(SEA), arc(8, 8.4, 3.9, 1.6, 60, 360, WHITE), polygon([(7.8, 2), (11.8, 4.5), (7.8, 7)], WHITE)],
    "sleep": [tile(DARK), (lambda x, y: math.hypot(x - 7.6, y - 8.3) <= 4.6 and math.hypot(x - 10, y - 6.2) > 4, ICE)],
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
    "person": [tile(SEA), disc(8, 5.9, 2.5, WHITE), box(3.7, 9.4, 8.6, 3.7, WHITE, 1.8)],
    # The sections of Settings, and what is in them.
    "set-system": [tile(DUSK), box(3, 3.8, 10, 6.8, WHITE, 1), box(4.1, 4.9, 7.8, 4.6, DEEP, 0.4), box(7.2, 10.4, 1.6, 1.8, WHITE),
                   box(5.2, 11.8, 5.6, 1.2, WHITE, 0.6)],
    "set-look": [tile(WARM), line(11.8, 3.6, 7.4, 8.4, 1.8, WHITE), disc(5.7, 10.3, 2.3, WHITE), line(3.6, 12.4, 5.4, 11.2, 1.2, WHITE)],
    "set-colours": [tile(DARK), disc(8, 5.6, 2.7, BLUE), disc(5.6, 9.8, 2.7, CORAL), disc(10.4, 9.8, 2.7, MINT)],
    "set-access": [tile(DEEP), disc(8, 4.2, 1.5, WHITE), line(3.9, 6.9, 12.1, 6.9, 1.3, WHITE), line(8, 7, 8, 9.4, 2, WHITE),
                   line(7.6, 9.4, 6, 13, 1.3, WHITE), line(8.4, 9.4, 10, 13, 1.3, WHITE)],
    "set-text": [tile(STEEL), line(3.4, 12, 6.2, 4.4, 1.4, WHITE), line(6.2, 4.4, 9, 12, 1.4, WHITE), line(4.4, 9.4, 8, 9.4, 1.2, WHITE),
                 disc(11.2, 10.4, 1.9, WHITE, 0.9), line(12.9, 8.6, 12.9, 12, 1, WHITE)],
    "set-key": [tile(WARM), disc(5.8, 8, 2.7, WHITE, 1.2), line(8.2, 8, 12.8, 8, 1.4, WHITE), line(12.4, 8, 12.4, 10.2, 1.3, WHITE),
                line(10.4, 8, 10.4, 9.8, 1.2, WHITE)],
    "set-add": [tile(SEA), line(8, 4, 8, 12, 1.7, WHITE), line(4, 8, 12, 8, 1.7, WHITE)],
    "set-sound": on_tile(DUSK, SPEAKER + [arc(8, 8, 3.2, 1.4, 45, 135, ICE), arc(8, 8, 6, 1.4, 45, 135, ICE)]),
    "set-bell": on_tile(WARM, BELL),
    "set-motion": on_tile(SEA, [disc(11, 8, 3.6, ICE), line(1.6, 5.2, 6, 5.2, 1.4, ICE), line(0.9, 8, 5, 8, 1.4, ICE),
                                line(1.6, 10.8, 6, 10.8, 1.4, ICE)]),
    "power": [tile(WARM), arc(8, 8.6, 4, 1.6, 38, 322, WHITE), line(8, 3.2, 8, 7.8, 1.6, WHITE)],
}


def folder(*mark):
    """A folder, with a mark on its front."""
    return [box(1, 2.6, 6.6, 5, DEEP, 1.4), box(1, 4, 14, 9.6, DEEP, 1.6), box(1, 5.2, 14, 8.6, SKY, 1.6)] + list(mark)


def sheet(*mark):
    """A sheet of paper, with something on it."""
    return [box(2.6, 1, 10.8, 14, STEEL, 1.6), box(3, 1.4, 10, 13.2, PAPER, 1.3)] + list(mark)


def lines(colour, x, y, w, count, gap=2.1):
    return [line(x, y + gap * i, x + (w if i < count - 1 else w * 0.6), y + gap * i, 0.9, colour) for i in range(count)]


NOTE = [disc(6.6, 11.2, 1.3, DEEP), line(7.6, 11, 7.6, 7.4, 0.8, DEEP), line(7.6, 7.4, 10.2, 6.8, 0.9, DEEP)]
HILLS = [polygon([(4.4, 11.8), (7, 8), (9.6, 11.8)], DEEP), polygon([(7.6, 11.8), (9.8, 9.2), (11.8, 11.8)], VIOLET)]
DOWN = [line(8, 7, 8, 11.4, 1.1, DEEP), line(6.2, 9.8, 8, 11.6, 1.1, DEEP), line(9.8, 9.8, 8, 11.6, 1.1, DEEP)]

# What the file manager shows, and its buttons and places, which are only lines.
ICONS.update({
    "folder": folder(),
    "folder-documents": folder(*lines(DEEP, 5.5, 7.6, 5, 3, 1.9)),
    "folder-downloads": folder(*DOWN),
    "folder-music": folder(*NOTE),
    "folder-pictures": folder(*HILLS),
    "folder-home": folder(polygon([(4.6, 9.6), (8, 6.4), (11.4, 9.6)], DEEP), box(5.7, 9.2, 4.6, 3.2, DEEP, 0.4),
                          box(7.3, 10.2, 1.4, 2.2, SKY)),
    "trash": [box(6, 0.9, 4, 2.4, STEEL, 1), box(3, 3, 10, 12, STEEL, 1.8), box(3.5, 3.4, 9, 11.1, FROST, 1.5),
              box(2, 2, 12, 2.2, STEEL, 1), line(6, 6.4, 6.2, 12.2, 0.9, STEEL), line(8, 6.4, 8, 12.2, 0.9, STEEL),
              line(10, 6.4, 9.8, 12.2, 0.9, STEEL)],
    "file": sheet(),
    "file-text": sheet(*lines(STEEL, 5, 4.6, 6, 5)),
    "file-picture": sheet(box(4.2, 4.6, 7.6, 7.2, ICE, 0.8), *HILLS),
    "file-sound": sheet(*NOTE),
    "file-app": [tile(DUSK), box(4, 5.4, 8, 6.6, WHITE, 1), line(4.4, 7.4, 11.6, 7.4, 0.8, VIOLET), line(8, 5.6, 8, 9.2, 1.1, VIOLET)],
    "back": [line(3.5, 8, 12.5, 8, 1.5, BLUE), line(3.5, 8, 7, 4.5, 1.5, BLUE), line(3.5, 8, 7, 11.5, 1.5, BLUE)],
    "forward": [line(3.5, 8, 12.5, 8, 1.5, BLUE), line(12.5, 8, 9, 4.5, 1.5, BLUE), line(12.5, 8, 9, 11.5, 1.5, BLUE)],
    "up": [line(8, 3.5, 8, 12.5, 1.5, BLUE), line(8, 3.5, 4.5, 7, 1.5, BLUE), line(8, 3.5, 11.5, 7, 1.5, BLUE)],
    "new-folder": folder(line(8, 6.8, 8, 12, 1.4, WHITE), line(5.4, 9.4, 10.6, 9.4, 1.4, WHITE)),
    "view-rows": [line(5.5, 4 + 4 * i, 13.5, 4 + 4 * i, 1.4, BLUE) for i in range(3)] + [disc(2.8, 4 + 4 * i, 0.9, BLUE) for i in range(3)],
    "view-grid": [box(2.4 + 6 * i, 2.4 + 6 * j, 5, 5, BLUE, 1.2) for i in range(2) for j in range(2)],
    "place-home": [line(2.2, 8, 8, 2.8, 1.4, BLUE), line(8, 2.8, 13.8, 8, 1.4, BLUE), line(4, 7.6, 4, 13.2, 1.4, BLUE),
                   line(12, 7.6, 12, 13.2, 1.4, BLUE), line(4, 13.2, 12, 13.2, 1.4, BLUE)],
    "place-desktop": [line(2.2, 3.4, 13.8, 3.4, 1.3, BLUE), line(2.2, 12.6, 13.8, 12.6, 1.3, BLUE), line(2.2, 3.4, 2.2, 12.6, 1.3, BLUE),
                      line(13.8, 3.4, 13.8, 12.6, 1.3, BLUE), box(4.2, 5.4, 2.4, 2.4, BLUE, 0.5), box(4.2, 8.8, 2.4, 2.4, BLUE, 0.5)],
    "place-documents": [line(4, 2.4, 4, 13.6, 1.3, BLUE), line(4, 2.4, 12, 2.4, 1.3, BLUE), line(12, 2.4, 12, 13.6, 1.3, BLUE),
                        line(4, 13.6, 12, 13.6, 1.3, BLUE), line(6.4, 6, 9.6, 6, 1.1, BLUE), line(6.4, 9, 9.6, 9, 1.1, BLUE)],
    "place-downloads": [line(8, 2.4, 8, 10, 1.4, BLUE), line(4.8, 7, 8, 10.2, 1.4, BLUE), line(11.2, 7, 8, 10.2, 1.4, BLUE),
                        line(3, 13.4, 13, 13.4, 1.4, BLUE)],
    "place-updates": [line(8, 2.6, 8, 10.6, 1.4, BLUE), line(4.8, 5.8, 8, 2.6, 1.4, BLUE), line(11.2, 5.8, 8, 2.6, 1.4, BLUE),
                      line(3, 13.4, 13, 13.4, 1.4, BLUE)],
    "place-music": [disc(5, 12, 2.1, BLUE), line(6.5, 12, 6.5, 3.6, 1.2, BLUE), line(6.5, 3.6, 12.5, 2.8, 1.5, BLUE),
                    line(12.5, 2.8, 12.5, 10.6, 1.2, BLUE), disc(11, 10.8, 2.1, BLUE)],
    "place-pictures": [line(2.4, 3.4, 13.6, 3.4, 1.3, BLUE), line(2.4, 12.6, 13.6, 12.6, 1.3, BLUE), line(2.4, 3.4, 2.4, 12.6, 1.3, BLUE),
                       line(13.6, 3.4, 13.6, 12.6, 1.3, BLUE), disc(10.4, 6.4, 1.2, BLUE), polygon([(3.4, 12), (6.4, 6.8), (9.8, 12)], BLUE)],
    "place-trash": [line(2.8, 4.2, 13.2, 4.2, 1.4, BLUE), line(6.4, 2.6, 9.6, 2.6, 1.3, BLUE), line(4.2, 4.4, 4.9, 13.4, 1.3, BLUE),
                    line(11.8, 4.4, 11.1, 13.4, 1.3, BLUE), line(4.9, 13.4, 11.1, 13.4, 1.3, BLUE), line(8, 6.8, 8, 11, 1.1, BLUE)],
    "place-computer": [line(2.4, 3.2, 13.6, 3.2, 1.3, BLUE), line(2.4, 10.6, 13.6, 10.6, 1.3, BLUE), line(2.4, 3.2, 2.4, 10.6, 1.3, BLUE),
                       line(13.6, 3.2, 13.6, 10.6, 1.3, BLUE), line(8, 10.8, 8, 13.4, 1.3, BLUE), line(5.4, 13.4, 10.6, 13.4, 1.3, BLUE)],
    # What came of a question.
    "mark-good": [disc(8, 8, 6.4, MINT), line(5.2, 8.2, 7.2, 10.3, 1.5, INK), line(7.2, 10.3, 11, 6, 1.5, INK)],
    "mark-bad": [disc(8, 8, 6.4, ROSE), line(5.8, 5.8, 10.2, 10.2, 1.5, WHITE), line(10.2, 5.8, 5.8, 10.2, 1.5, WHITE)],
    "mark-warning": [disc(8, 8, 6.4, (224, 156, 52)), line(8, 4.6, 8, 8.8, 1.6, WHITE), disc(8, 11.5, 0.95, WHITE)],
    "mark-wait": [disc(4 + 4 * i, 8, 1.3, STEEL) for i in range(3)],
    # The pages of System Monitor, and what opens and closes that list.
    "nav-menu": [line(2.4, y, 13.6, y, 1.3, BLUE) for y in (4, 8, 12)],
    "nav-processes": [line(2.2, 2.4, 13.8, 2.4, 1.3, BLUE), line(2.2, 13.6, 13.8, 13.6, 1.3, BLUE), line(2.2, 2.4, 2.2, 13.6, 1.3, BLUE),
                      line(13.8, 2.4, 13.8, 13.6, 1.3, BLUE), line(2.2, 6.2, 13.8, 6.2, 1.2, BLUE), line(7, 6.2, 7, 13.6, 1.2, BLUE)],
    "nav-performance": [line(1.6, 9, 4.4, 9, 1.4, BLUE), line(4.4, 9, 6.4, 3, 1.4, BLUE), line(6.4, 3, 9.4, 13, 1.4, BLUE),
                        line(9.4, 13, 11.4, 9, 1.4, BLUE), line(11.4, 9, 14.4, 9, 1.4, BLUE)],
    "nav-users": [disc(5.8, 5.2, 2.6, BLUE), box(1.4, 9, 8.8, 4.6, BLUE, 2.2), disc(11.2, 5.8, 2, BLUE), box(11, 9.4, 3.8, 4.2, BLUE, 1.6)],
    "nav-details": [line(5.6, 3.6 + 4.4 * i, 13.8, 3.6 + 4.4 * i, 1.4, BLUE) for i in range(3)] + [box(1.8, 2.6 + 4.4 * i, 2, 2, BLUE, 0.5) for i in range(3)],
    "nav-services": [arc(8, 8, 3.9, 1.7, 0, 360, BLUE)] + [line(8 + 4.6 * math.cos(a), 8 + 4.6 * math.sin(a), 8 + 6 * math.cos(a), 8 + 6 * math.sin(a), 2, BLUE)
                                                          for a in (i * math.pi / 4 for i in range(8))],
    "nav-messages": [line(2, 3, 14, 3, 1.3, BLUE), line(2, 11, 6.6, 11, 1.3, BLUE), line(9.4, 11, 14, 11, 1.3, BLUE), line(2, 3, 2, 11, 1.3, BLUE),
                     line(14, 3, 14, 11, 1.3, BLUE), line(6.6, 11, 6.6, 14, 1.3, BLUE), line(6.6, 14, 9.4, 11, 1.3, BLUE), line(5, 7, 11, 7, 1.2, BLUE)],
    # What Files does, in its bar and its menus.
    "do-new": [disc(8, 8, 6.4, BLUE, 5.1), line(8, 5, 8, 11, 1.3, BLUE), line(5, 8, 11, 8, 1.3, BLUE)],
    "do-cut": [disc(4.6, 12, 2.2, BLUE, 1), disc(11.4, 12, 2.2, BLUE, 1), line(5.6, 10.2, 11, 2, 1.2, BLUE), line(10.4, 10.2, 5, 2, 1.2, BLUE)],
    "do-copy": [box(1.8, 1.8, 8.8, 9.6, BLUE, 1.8), box(3, 3, 6.4, 7.2, FROST, 0.9), box(5.4, 4.6, 8.8, 9.6, BLUE, 1.8),
                box(6.6, 5.8, 6.4, 7.2, FROST, 0.9)],
    "do-paste": [box(2.8, 2.4, 10.4, 12, BLUE, 1.8), box(4, 3.6, 8, 9.6, FROST, 0.9), box(5.4, 1.2, 5.2, 3.2, BLUE, 1), line(6, 7.4, 10, 7.4, 1, BLUE),
                 line(6, 10, 10, 10, 1, BLUE)],
    "do-rename": [line(1.8, 5, 8, 5, 1.2, BLUE), line(1.8, 5, 1.8, 11, 1.2, BLUE), line(1.8, 11, 8, 11, 1.2, BLUE), line(13, 5, 14.2, 5, 1.2, BLUE),
                  line(14.2, 5, 14.2, 11, 1.2, BLUE), line(13, 11, 14.2, 11, 1.2, BLUE), line(10.5, 2.6, 10.5, 13.4, 1.2, BLUE),
                  line(9, 2.4, 12, 2.4, 1.2, BLUE), line(9, 13.6, 12, 13.6, 1.2, BLUE), line(4.2, 8, 7.4, 8, 1.4, BLUE)],
    "do-sort": [line(4.8, 3, 4.8, 13, 1.3, BLUE), line(4.8, 3, 2.2, 5.6, 1.3, BLUE), line(4.8, 3, 7.4, 5.6, 1.3, BLUE), line(11.2, 3, 11.2, 13, 1.3, BLUE),
                line(11.2, 13, 8.6, 10.4, 1.3, BLUE), line(11.2, 13, 13.8, 10.4, 1.3, BLUE)],
    "do-more": [disc(3.2 + 4.8 * i, 8, 1.3, BLUE) for i in range(3)],
    "do-refresh": [arc(8, 8, 5, 1.4, 50, 350, BLUE), polygon([(7.6, 0.6), (12, 3.2), (7.6, 5.8)], BLUE)],
    "do-find": [disc(6.8, 6.8, 4.7, BLUE, 3.3), line(10.4, 10.4, 13.6, 13.6, 1.5, BLUE)],
    "do-pane": [box(1.6, 2.6, 12.8, 10.8, BLUE, 2), box(2.8, 3.8, 6, 8.4, FROST, 0.8), box(10, 3.8, 3.2, 8.4, ICE, 0.8)],
    "do-open": [line(8, 2.6, 3, 2.6, 1.3, BLUE), line(3, 2.6, 3, 13.2, 1.3, BLUE), line(3, 13.2, 13.2, 13.2, 1.3, BLUE), line(13.2, 13.2, 13.2, 8.4, 1.3, BLUE),
                line(7.4, 8.8, 13.4, 2.6, 1.3, BLUE), line(9.8, 2.6, 13.4, 2.6, 1.3, BLUE), line(13.4, 2.6, 13.4, 6.2, 1.3, BLUE)],
    "do-window": [line(2.2, 3, 13.8, 3, 1.3, BLUE), line(2.2, 13, 13.8, 13, 1.3, BLUE), line(2.2, 3, 2.2, 13, 1.3, BLUE), line(13.8, 3, 13.8, 13, 1.3, BLUE),
                  line(2.2, 6, 13.8, 6, 1.2, BLUE)],
    "do-tab": [line(1.8, 12.8, 14.2, 12.8, 1.3, BLUE), line(3.4, 12.8, 3.4, 4.4, 1.3, BLUE), line(3.4, 4.4, 12.6, 4.4, 1.3, BLUE), line(12.6, 4.4, 12.6, 12.8, 1.3, BLUE),
               line(8, 6.4, 8, 10.8, 1.1, BLUE), line(5.8, 8.6, 10.2, 8.6, 1.1, BLUE)],
    "do-path": [line(5.8, 10.2, 10.2, 5.8, 1.3, BLUE), arc(4.8, 11.2, 2.9, 1.3, 120, 330, BLUE), arc(11.2, 4.8, 2.9, 1.3, 0, 150, BLUE),
                arc(11.2, 4.8, 2.9, 1.3, 300, 360, BLUE)],
    "do-properties": [disc(8, 8, 6.4, BLUE, 5.1), disc(8, 5, 0.95, BLUE), line(8, 7.6, 8, 11.2, 1.4, BLUE)],
    "do-back": [line(3, 6, 10, 6, 1.4, BLUE), line(3, 6, 6, 3, 1.4, BLUE), line(3, 6, 6, 9, 1.4, BLUE), arc(10, 9.2, 3.2, 1.4, 0, 180, BLUE),
                line(6.4, 12.4, 10, 12.4, 1.4, BLUE)],
    "do-all": [box(2.2, 2.2, 11.6, 11.6, BLUE, 2.2), line(5, 8.2, 7.2, 10.4, 1.5, WHITE), line(7.2, 10.4, 11.2, 5.8, 1.5, WHITE)],
    "do-close": [line(4.4, 4.4, 11.6, 11.6, 1.2, STEEL), line(11.6, 4.4, 4.4, 11.6, 1.2, STEEL)],
    "place-disk": [box(1.8, 4.4, 12.4, 7.2, BLUE, 1.6), box(3.1, 5.7, 9.8, 4.6, FROST, 0.6), disc(10.8, 8, 1, BLUE)],
})

# The icons of the apps in user/apps, one big one each (--app NAME FILE).
APP_ICONS = {
    "filemanager": folder(line(5.4, 10.6, 10.6, 10.6, 1.4, WHITE)),
    "texteditor": [tile(PAPER), *lines(STEEL, 3.6, 4.4, 7.4, 4, 2.4), line(8.4, 10.6, 12.6, 5.2, 2.5, BLUE),
                   polygon([(7.1, 12.4), (7.4, 9.9), (9.4, 11.4)], INK)],
    "appmanager": [tile(DUSK)] + [box(3 + 5.4 * i, 3 + 5.4 * j, 4.6, 4.6, WHITE, 1.2) for i, j in ((0, 0), (1, 0), (0, 1))] +
                  [line(10.7, 8.9, 10.7, 12.9, 1.4, MINT), line(8.7, 10.9, 12.7, 10.9, 1.4, MINT)],
    "mines": [tile(PAPER), disc(8, 8.6, 3.7, INK), disc(6.7, 7.3, 0.9, WHITE)] +
             [line(8 + 3.4 * x, 8.6 + 3.4 * y, 8 + 5.2 * x, 8.6 + 5.2 * y, 1.2, INK)
              for x, y in ((1, 0), (-1, 0), (0, 1), (0, -1), (0.7, 0.7), (-0.7, 0.7), (0.7, -0.7), (-0.7, -0.7))],
    "skylands": [tile(DUSK), disc(11.6, 4.4, 1.5, WHITE), polygon([(2.4, 8.6), (13.6, 8.6), (9.6, 11.6), (8, 14), (5.6, 11.4)], STEEL),
                 box(2.2, 7.4, 11.6, 1.8, MINT, 0.9), polygon([(4, 7.6), (6.6, 3.4), (9.2, 7.6)], ICE)],
    "imageviewer": ICONS["picture"],
    "browser": [tile(DUSK), disc(8, 8, 5.4, WHITE), arc(8, 8, 4.6, 0.9, 0, 360, BLUE), line(3.4, 8, 12.6, 8, 0.9, BLUE),
                line(8, 3.4, 8, 12.6, 0.9, BLUE), arc(3.4, 8, 5.6, 0.9, 55, 125, BLUE), arc(12.6, 8, 5.6, 0.9, 235, 305, BLUE)],
    "calculator": [tile(DARK), box(3, 2.8, 10, 3, ICE, 0.9)] +
                  [box(3 + 2.7 * i, 7.2 + 2.2 * j, 1.9, 1.5, BLUE if i == 3 else PAPER, 0.5) for i in range(4) for j in range(3)],
    "systemmonitor": [tile(SEA), box(2, 3, 12, 10, DARK, 1.6), line(3.4, 9, 5.6, 9, 1.1, MINT), line(5.6, 9, 7, 5.4, 1.1, MINT),
                      line(7, 5.4, 9, 11, 1.1, MINT), line(9, 11, 10.4, 8, 1.1, MINT), line(10.4, 8, 12.6, 8, 1.1, MINT)],
    "logviewer": [tile(PAPER), box(1.2, 1.2, 13.6, 13.6, DARK, 3.2)] +
                 [disc(4.2, 4.6 + 3.4 * i, 0.95, c) for i, c in enumerate((MINT, CORAL, MINT))] +
                 [line(6.4, 4.6 + 3.4 * i, x, 4.6 + 3.4 * i, 1.1, ICE) for i, x in enumerate((12, 10.4, 11.4))],
    "disks": [tile(DARK), box(2.6, 4.6, 10.8, 6.8, ICE, 1.6), box(3.4, 5.4, 9.2, 3.2, DEEP, 0.9), disc(11.2, 10, 0.75, MINT),
              line(4.2, 10, 8, 10, 0.9, STEEL)],
    "networkcheck": [tile(DEEP), arc(8, 8, 5, 1.2, 0, 360, WHITE), line(3, 8, 13, 8, 1, WHITE), line(8, 3, 8, 13, 1, WHITE),
                arc(3.4, 8, 5.6, 1, 55, 125, WHITE), arc(12.6, 8, 5.6, 1, 235, 305, WHITE)],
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
    if len(sys.argv) == 4 and sys.argv[1] == "--app":
        write_bmp(sys.argv[3], draw(APP_ICONS.get(sys.argv[2], ICONS["program"]), 96))
        return
    for name, shapes in ICONS.items():
        for size in (16, 32, 48):
            write_bmp(os.path.join(sys.argv[1], "%s-%d.bmp" % (name, size)), draw(shapes, size))


if __name__ == "__main__":
    main()
