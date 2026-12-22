/* Smooth text in the desktop's font, at any size: a TrueType font drawn
   with soft edges. Text is UTF-8. `size` is the font's size in pixels
   (13 is what the desktop uses), a tab is as wide as four spaces, and a line is font_height(size) high.

   The font is FONT_FILE. Without it, text shows in the 8x16 font that is
   built in. The terminal uses that one always (canvas_glyph): there every
   character must be as wide. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "canvas.h"

#define FONT_FILE "/fonts/DejaVuSans.ttf"

/* Draw `text` with its top left corner at (x, y). */
void font_draw(struct canvas *c, int x, int y, const char *text, uint32_t colour, int size);

/* Its first `n` bytes only. */
void font_draw_part(struct canvas *c, int x, int y, const char *text, size_t n, uint32_t colour, int size);

/* The same, but no wider than `width`: what does not fit becomes "…". */
void font_draw_in(struct canvas *c, int x, int y, int width, const char *text, uint32_t colour, int size);

int font_height(int size);
int font_width(const char *text, int size);
/* The width of the first `n` bytes: where a cursor goes. */
int font_width_of(const char *text, size_t n, int size);
/* The byte position in `text` nearest to `x` pixels from its start; and in
   its first `n` bytes. */
size_t font_position(const char *text, int x, int size);
size_t font_position_in(const char *text, size_t n, int x, int size);
/* How many of the first `n` bytes fit in `width` pixels: whole characters. */
size_t font_fit(const char *text, size_t n, int width, int size);

/* Use the font in `file` (which must stay there) instead: for tests. False
   if it is not a TrueType font we can use. NULL: back to FONT_FILE. */
bool font_use(const uint8_t *file, size_t length);
