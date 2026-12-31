#pragma once
#include <stdint.h>

/* The text font (item 64): Spleen 8x16 by Frederic Cambus (BSD 2-clause),
   turned into kernel/drivers/console/font8x16.h by tools/bdf_to_c.py when get-deps.sh runs.
   Each glyph is FONT_H rows of one byte; bit 7 is the leftmost pixel. */
#define FONT_W 8
#define FONT_H 16

/* The glyph for `c`; characters past ASCII show as '?'. */
const uint8_t *font_glyph(char c);
