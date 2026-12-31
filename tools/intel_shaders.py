#!/usr/bin/env python3
"""Makes kernel/drivers/graphics/intel_shaders.h of what Mesa printed for the shaders in
tools/intel_shaders (compile.c there says how).
Usage: intel_shaders.py DIRECTORY-WITH-THE-FOUR-TEXTS > kernel/drivers/graphics/intel_shaders.h"""
import re
import struct
import sys

NAMES = ("picture", "shrink", "blur", "glass")
CODE = re.compile(r"^((?:[0-9a-f]{2} ){16}) *(\S.*?)\s*$")


def kernels(text):
    """The instructions of the last version for 8 pixels at once, and of that for 16."""
    found = {}
    for part in re.split(r"^(?=SIMD(?:8|16) shader:)", text, flags=re.M)[1:]:
        width = int(re.match(r"SIMD(\d+)", part).group(1))
        count = int(re.search(r"shader: (\d+) instructions", part).group(1))
        lines = [CODE.match(line) for line in part.split("END B0")[0].splitlines()]
        code = [(struct.unpack("<4I", bytes.fromhex(m.group(1))), re.sub(r"/\*.*?\*/|\s+", " ", m.group(2))) for m in lines if m]
        if len(code) != count:
            sys.exit(f"{count} instructions, but {len(code)} found: compiled without nocompact?")
        found[width] = code
    return found[8], found[16]


print("""#pragma once
#include <stdint.h>

/* The programs that Bay Trail's 3D engine runs for each pixel, made by tools/intel_shaders.py from the
   sources in tools/intel_shaders: do not change them here. Each is there twice, for 8 and for 16 pixels at
   once: the card takes what fits. In both, registers 4 (6) and on have the constants, three at most, or one
   if the shader has only c[0] and c[1], and after them comes how `p` changes from pixel to pixel. */
""")
for name in NAMES:
    with open(f"{sys.argv[1]}/{name}.txt", encoding="utf-8") as f:
        both = kernels(f.read())
    for width, code in zip((8, 16), both):
        print(f"static const uint32_t {name}_{width}[] = {{")
        for words, says in code:
            print("    " + " ".join(f"0x{w:08X}," for w in words) + f"   /* {' '.join(says.split('{')[0].split())} */")
        print("};\n")
