#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "limine.h"

/* A rectangle of 32-bit pixels, 0x00RRGGBB, that we can draw into: the
   screen itself, the back buffer, or (later) a window. `pitch` is how many
   pixels one row takes in memory, which can be more than `width`. */
struct canvas {
    uint32_t *pixels;
    int width, height;
    int pitch;
};

#define RGB(r, g, b) ((uint32_t)(r) << 16 | (uint32_t)(g) << 8 | (uint32_t)(b))

/* ---- Drawing on any canvas. Everything is clipped to the canvas, so a
   shape may hang over the edges, or lie wholly outside. ---------------- */

void gfx_fill(struct canvas *c, int x, int y, int w, int h, uint32_t colour);
void gfx_pixel(struct canvas *c, int x, int y, uint32_t colour);
void gfx_line(struct canvas *c, int x0, int y0, int x1, int y1, uint32_t colour);
void gfx_circle(struct canvas *c, int cx, int cy, int r, uint32_t colour, bool filled);

/* Text in the 8x16 font (font.h), each font pixel drawn as a scale x
   scale square, so a line is 16 * scale pixels high. Only the letters are
   drawn: what is behind them shows through. */
#define GFX_TEXT_H 16
void gfx_text(struct canvas *c, int x, int y, const char *text, uint32_t colour, int scale);
int gfx_text_width(const char *text, int scale);

/* A canvas that is the part (x, y, w, h) of `c`, cut to fit inside it
   (step 55). It shares c's pixels: drawing on it draws on c, and nothing
   drawn on it can land outside the part. Width 0 if nothing is left. */
struct canvas gfx_part(const struct canvas *c, int x, int y, int w, int h);

/* Copy all of `from` to (x, y) on `to`. */
void gfx_blit(struct canvas *to, int x, int y, const struct canvas *from);

/* Step 54: colours you can see through. The top byte of a pixel is its
   alpha: 255 covers what is behind, 0 is invisible, 128 is half and half. */
#define ARGB(a, r, g, b) ((uint32_t)(a) << 24 | RGB(r, g, b))

/* Fill a rectangle with `colour`, letting (255 - alpha) of what is behind
   show through. */
void gfx_fill_alpha(struct canvas *c, int x, int y, int w, int h, uint32_t colour, int alpha);

/* Draw `from` scaled to w x h at (x, y), mixing each pixel with what is
   behind by its alpha. With w and h the picture's own size it is 1:1. */
void gfx_image(struct canvas *to, int x, int y, int w, int h, const struct canvas *from);

/* ---- The screen --------------------------------------------------------- */

/* Remember Limine's framebuffer. Draws nothing yet. */
void gfx_init(struct limine_framebuffer *fb);

/* Draw the picture shown while the kernel boots, straight on the screen:
   it needs no memory, so it can come first. The console must be paused. */
void gfx_boot_splash(void);

/* The machine sleeps: the screen is black, whatever is drawn, until this is
   called with false. Then what should be there shows again. */
void gfx_dark(bool on);

/* The machine is about to switch off or restart: whoever gives the screen
   back from now on (gfx_end) leaves a picture that says `note`, and not the
   text console. NULL: it did not happen, so the console may show again. The
   text stays if the console has the screen already. */
void gfx_going_down(const char *note);
/* Wait until that shows, but not for long: just before the machine goes off.
   The desktop's last thread may still be in gfx_end, drawing it. */
void gfx_wait_gone(void);

/* Never draw on the screen again: the kernel is halting, and its last
   message needs the screen (console_take_over). */
void gfx_stop(void);

/* Map the framebuffer write-combining (item 48), once the kernel's own
   page tables are in and the PAT is set up. Writes to it then go out in
   bursts instead of one uncached store at a time. False if the CPU has no
   PAT or there is no screen: it stays as it was. */
bool gfx_write_combining(void);

/* Print the screen's size, how its memory is cached, and what the card does. */
void gfx_info(void);

/* Take over the screen: the text console stops drawing (it still keeps
   what is printed), and we get the back buffer, a canvas in RAM the size
   of the screen. NULL if there is no screen, someone else has it, or there
   is no memory for the back buffer. */
struct canvas *gfx_begin(void);

/* The screen's size now. False if there is no screen. A display server can have
   another one than the console (gfx_take). */
bool gfx_screen_size(int *width, int *height);

/* The same as gfx_begin, but the back buffer is the caller's: width x
   height pixels with no gaps, which must stay until gfx_end. False if there
   is no screen or someone else has it. */
bool gfx_begin_with(uint32_t *pixels);

/* The same with the graphics card (gpu.h), if there is one, for a display server.
   First take the screen: `width` and `height` are what the picture should have.
   Another size works too, but without a card only what fits shows. Then give it the
   picture, in one piece in memory. Both may sleep. gfx_end ends it, after gfx_take
   alone too. */
bool gfx_take(int *width, int *height);
void gfx_set_picture(uint32_t *pixels, int width, int height);

/* For the card's driver: is the firmware's framebuffer in these bytes of physical
   memory? And for gpu.c: the card is gone, so go on without it. */
bool gfx_screen_is_in(uint64_t phys, uint64_t bytes);
struct gpu;
void gfx_card_lost(struct gpu *g);

/* Copy a rectangle of the back buffer to the screen, or all of it. Several at once
   (gfx_present_parts) also show at once if there is a card. */
void gfx_present(int x, int y, int w, int h);
struct gpu_rect;
#define GFX_MAX_PARTS 64
void gfx_present_parts(const struct gpu_rect *parts, int count);
void gfx_present_all(void);

/* The card draws, instead of showing the back buffer (gpu.h). 0, -ENOTSUP or -EIO. For
   drawing.c. And whether it may: gfx draw on|off. */
struct display_draw;
bool gfx_can_draw(void);
int64_t gfx_draw(const struct display_draw *commands, int count);
bool gfx_allow_drawing(bool yes);

/* The mouse pointer (step 53). A card draws it. Without one it is drawn on the screen only, never in
   the back buffer, so drawing never has to work around it. Moving it
   copies its old place from the back buffer (wiping it out) and draws
   it at the new place. gfx_present draws it again where it overlaps. */
void gfx_cursor(int x, int y, bool visible);

/* Give the screen back to the console, which draws its text again. */
void gfx_end(void);
