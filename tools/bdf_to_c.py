#!/usr/bin/env python3
"""Turn an 8-pixel-wide BDF bitmap font into a C header: one array of
128 glyphs (ASCII), `height` bytes each, one byte per row, with the
leftmost pixel in bit 7 (as in the BDF file). Characters the font lacks
are left blank.

    tools/bdf_to_c.py FONT.bdf OUT.h NAME [more]

With "more", the characters from 128 on instead: an array of { character,
rows } in the order of the characters.

get-deps.sh uses it for the Spleen 8x16 font. Python's standard library
only."""
import sys


def main():
    source, out, name = sys.argv[1:4]
    more = sys.argv[4:] == ["more"]
    width = height = descent = None
    glyphs = {}
    code = None
    rows = None
    box = None
    for line in open(source, encoding="latin-1"):
        words = line.split()
        if not words:
            continue
        if words[0] == "FONTBOUNDINGBOX":
            width, height, _, descent = (int(w) for w in words[1:5])
        elif words[0] == "ENCODING":
            code = int(words[1])
        elif words[0] == "BBX":
            box = [int(w) for w in words[1:5]]
        elif words[0] == "BITMAP":
            rows = []
        elif words[0] == "ENDCHAR":
            if code is not None and (128 <= code <= 0xFFFF if more else 0 <= code < 128) and rows is not None:
                # Place the glyph's own box inside the font's cell.
                bw, bh, bx, by = box
                cell = [0] * height
                top = height - (by - descent) - bh
                for i, value in enumerate(rows):
                    r = top + i
                    if 0 <= r < height:
                        cell[r] = (value >> bx) & 0xFF if bx >= 0 else (value << -bx) & 0xFF
                glyphs[code] = cell
            code, rows, box = None, None, None
        elif rows is not None:
            value = int(words[0], 16)
            bits = len(words[0]) * 4
            rows.append(value >> (bits - 8) if bits > 8 else value)
    if width != 8:
        sys.exit("bdf_to_c: %s is %d pixels wide; only 8 is supported" % (source, width))
    with open(out, "w") as f:
        f.write("/* Made by tools/bdf_to_c.py from %s: do not edit. */\n" % source.split("/")[-1])
        f.write("#pragma once\n#include <stdint.h>\n\n")
        if more:
            f.write("static const struct { uint16_t character; uint8_t rows[%d]; } %s[] = {\n" % (height, name))
            for c in sorted(glyphs):
                f.write("    { 0x%04x, { %s } },\n" % (c, ", ".join("0x%02x" % b for b in glyphs[c])))
            f.write("};\n")
            return
        f.write("#define %s_HEIGHT %d\n\n" % (name.upper(), height))
        f.write("static const uint8_t %s[128][%d] = {\n" % (name, height))
        for c in range(128):
            cell = glyphs.get(c, [0] * height)
            label = chr(c) if 32 < c < 127 and chr(c) not in "\\*/" else "0x%02x" % c
            f.write("    { %s },  /* %s */\n" % (", ".join("0x%02x" % b for b in cell), label))
        f.write("};\n")


if __name__ == "__main__":
    main()
