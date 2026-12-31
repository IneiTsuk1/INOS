/* Drawing on any rectangle of 0x00RRGGBB pixels: a window, the screen, or
   a part of either. Everything is clipped, so a shape may hang over the
   edges. (The kernel's gfx.c has the same for its own few pictures.) */
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct canvas {
    uint32_t *pixels;
    int width, height;
    int pitch;                      /* pixels from one row to the next */
};

#ifndef RGB
#define RGB(r, g, b) ((uint32_t)(r) << 16 | (uint32_t)(g) << 8 | (uint32_t)(b))
#endif

#define CANVAS_TEXT_W 8             /* one character, at scale 1 */
#define CANVAS_TEXT_H 16

/* From now on, what this program draws keeps its alpha: the top byte of a
   pixel is how solid it is, and drawing on a clear pixel leaves it partly
   clear. For panels (panel.h), which the desktop puts on glass. */
void canvas_keep_alpha(void);
void canvas_set_alpha(bool keep);         /* or, for a while, not any more */
void canvas_clear(struct canvas *c, int x, int y, int w, int h);
/* Put such a picture over another one. */
void canvas_layer(struct canvas *to, int x, int y, const struct canvas *from);

void canvas_fill(struct canvas *c, int x, int y, int w, int h, uint32_t colour);
/* The same, letting (255 - alpha) of what is behind show through. */
void canvas_fill_alpha(struct canvas *c, int x, int y, int w, int h, uint32_t colour, int alpha);
/* A rectangle with round corners, `radius` pixels, and soft edges there. */
void canvas_round(struct canvas *c, int x, int y, int w, int h, int radius, uint32_t colour, int alpha);
/* How much of its pixel (x, y) such a rectangle covers: 0 to 255. */
int canvas_round_cover(int x, int y, int w, int h, int radius);
void canvas_line(struct canvas *c, int x0, int y0, int x1, int y1, uint32_t colour);

/* Text (UTF-8) in the 8x16 font, each font pixel a scale x scale square.
   Only the letters are drawn: what is behind them shows. font.h has a font
   that is easier to read. */
void canvas_text(struct canvas *c, int x, int y, const char *text, uint32_t colour, int scale);
int canvas_text_width(const char *text, int scale);

/* One character, with its background: for a terminal's cells. */
void canvas_glyph(struct canvas *c, int x, int y, int character, uint32_t colour, uint32_t behind);

/* Colour w x h pixels, each as much as its byte in `cover` says: 0 not at
   all, 255 completely. */
void canvas_cover(struct canvas *c, int x, int y, int w, int h, const uint8_t *cover, uint32_t colour);

/* The part (x, y, w, h) of `c`, cut to fit. It shares c's pixels, and
   nothing drawn on it lands outside it. Width 0 if nothing is left. */
struct canvas canvas_part(const struct canvas *c, int x, int y, int w, int h);

/* Copy all of `from` to (x, y). */
void canvas_blit(struct canvas *to, int x, int y, const struct canvas *from);

/* Make each pixel `alpha` (of 255) of the way to `other`'s, which is as large. */
void canvas_mix(struct canvas *c, const struct canvas *other, int alpha);

/* Draw `from` scaled to w x h, mixing by each pixel's alpha (its top byte). */
void canvas_image(struct canvas *to, int x, int y, int w, int h, const struct canvas *from);

/* The same, but smooth: for photographs. Without alpha. */
void canvas_photo(struct canvas *to, int x, int y, int w, int h, const struct canvas *from);

/* A smaller copy, each pixel the mean of those it covers. Its pixels are from
   malloc; NULL if there is not enough memory. */
struct canvas canvas_shrink(const struct canvas *from, int width, int height);

/* Read a picture's file: *out has pixels from malloc, with alpha. NULL, or
   what is wrong with it. The older name of picture_load (picture.h). */
const char *bmp_load(const char *path, struct canvas *out);
