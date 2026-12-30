#include "gfx.h"
#include "console.h"
#include "heap.h"
#include "string.h"
#include "vmm.h"
#include "print.h"
#include "font.h"
#include "thread.h"

static struct canvas screen;        /* the framebuffer: what the monitor shows */
static struct canvas back;          /* the back buffer: in RAM, same size     */
static bool have_screen;
static const char *going_down;      /* what gfx_end shows, or NULL           */
static bool in_use;                 /* someone has taken over the screen     */
static volatile bool dark;          /* gfx_dark: the machine sleeps             */
static volatile bool stopped;       /* gfx_stop: the kernel is halting       */

/* The mouse pointer (step 53): an arrow, X for black, . for white, and
   space for "let what is behind show". The tip is at the top left. */
#define CURSOR_W 12
#define CURSOR_H 19
static const char *const arrow[CURSOR_H] = {
    "X           ",
    "XX          ",
    "X.X         ",
    "X..X        ",
    "X...X       ",
    "X....X      ",
    "X.....X     ",
    "X......X    ",
    "X.......X   ",
    "X........X  ",
    "X.........X ",
    "X......XXXXX",
    "X...X..X    ",
    "X..XX..X    ",
    "X.X  X..X   ",
    "XX   X..X   ",
    "X     X..X  ",
    "      X..X  ",
    "       XX   ",
};
static int cursor_x, cursor_y;
static bool cursor_visible;

/* Fill `count` pixels with one instruction: `rep stosl` stores EAX count
   times. Copies use memcpy, which moves 8 bytes at a time (item 61). */
static inline void fill_pixels(uint32_t *to, uint32_t colour, size_t count) {
    __asm__ volatile ("rep stosl" : "+D"(to), "+c"(count) : "a"(colour) : "memory");
}

static inline void copy_pixels(uint32_t *to, const uint32_t *from, size_t count) {
    memcpy(to, from, count * sizeof(uint32_t));
}

/* Cut the rectangle (*x, *y, *w, *h) down to the part inside the canvas.
   Returns false if nothing is left. */
static bool clip(const struct canvas *c, int *x, int *y, int *w, int *h) {
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > c->width)  *w = c->width - *x;
    if (*y + *h > c->height) *h = c->height - *y;
    return *w > 0 && *h > 0;
}

void gfx_fill(struct canvas *c, int x, int y, int w, int h, uint32_t colour) {
    if (!clip(c, &x, &y, &w, &h)) return;
    for (int row = y; row < y + h; row++) {
        fill_pixels(c->pixels + (size_t)row * c->pitch + x, colour, (size_t)w);
    }
}

void gfx_pixel(struct canvas *c, int x, int y, uint32_t colour) {
    if (x >= 0 && y >= 0 && x < c->width && y < c->height) {
        c->pixels[(size_t)y * c->pitch + x] = colour;
    }
}

/* Bresenham's line: step one pixel at a time along the longer direction,
   and keep an error term that says when to step along the shorter one.
   Only adds and compares, no division. */
void gfx_line(struct canvas *c, int x0, int y0, int x1, int y1, uint32_t colour) {
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;   /* dy is negative */
    int error = dx + dy;
    for (;;) {
        gfx_pixel(c, x0, y0, colour);
        if (x0 == x1 && y0 == y1) break;
        int twice = 2 * error;
        if (twice >= dy) { error += dy; x0 += sx; }
        if (twice <= dx) { error += dx; y0 += sy; }
    }
}

/* The midpoint circle: work out one eighth of the circle, from the top
   going right, and mirror it eight ways. A filled circle draws a
   horizontal line between each pair of mirrored points instead. */
void gfx_circle(struct canvas *c, int cx, int cy, int r, uint32_t colour, bool filled) {
    int x = r, y = 0, error = 1 - r;
    while (x >= y) {
        if (filled) {
            gfx_fill(c, cx - x, cy + y, 2 * x + 1, 1, colour);
            gfx_fill(c, cx - x, cy - y, 2 * x + 1, 1, colour);
            gfx_fill(c, cx - y, cy + x, 2 * y + 1, 1, colour);
            gfx_fill(c, cx - y, cy - x, 2 * y + 1, 1, colour);
        } else {
            gfx_pixel(c, cx + x, cy + y, colour); gfx_pixel(c, cx - x, cy + y, colour);
            gfx_pixel(c, cx + x, cy - y, colour); gfx_pixel(c, cx - x, cy - y, colour);
            gfx_pixel(c, cx + y, cy + x, colour); gfx_pixel(c, cx - y, cy + x, colour);
            gfx_pixel(c, cx + y, cy - x, colour); gfx_pixel(c, cx - y, cy - x, colour);
        }
        y++;
        if (error < 0) {
            error += 2 * y + 1;
        } else {
            x--;
            error += 2 * (y - x) + 1;
        }
    }
}

void gfx_text(struct canvas *c, int x, int y, const char *text, uint32_t colour, int scale) {
    if (scale < 1) return;
    for (; *text; text++, x += FONT_W * scale) {
        if (x >= c->width || y >= c->height || y + FONT_H * scale <= 0) break;
        if (x + FONT_W * scale <= 0) continue;
        const uint8_t *glyph = font_glyph(*text);
        for (int gy = 0; gy < FONT_H; gy++) {
            uint8_t bits = glyph[gy];
            for (int gx = 0; bits; gx++, bits = (uint8_t)(bits << 1)) {
                if (!(bits & 0x80)) continue;                /* bit 7 is the leftmost pixel */
                if (scale == 1) gfx_pixel(c, x + gx, y + gy, colour);
                else gfx_fill(c, x + gx * scale, y + gy * scale, scale, scale, colour);
            }
        }
    }
}

int gfx_text_width(const char *text, int scale) {
    return (int)strlen(text) * FONT_W * scale;
}

struct canvas gfx_part(const struct canvas *c, int x, int y, int w, int h) {
    struct canvas part = { c->pixels, 0, 0, c->pitch };
    if (clip(c, &x, &y, &w, &h)) {
        part.pixels = c->pixels + (size_t)y * c->pitch + x;
        part.width = w;
        part.height = h;
    }
    return part;
}

void gfx_blit(struct canvas *to, int x, int y, const struct canvas *from) {
    int w = from->width, h = from->height, from_x = 0, from_y = 0;
    if (x < 0) from_x = -x;                     /* the part cut off on the left */
    if (y < 0) from_y = -y;
    if (!clip(to, &x, &y, &w, &h)) return;
    for (int row = 0; row < h; row++) {
        copy_pixels(to->pixels + (size_t)(y + row) * to->pitch + x,
                    from->pixels + (size_t)(from_y + row) * from->pitch + from_x, (size_t)w);
    }
}

/* ---- Alpha (step 54) ---------------------------------------------------- */

/* Mix one channel: `alpha` parts of `over` and 255 - alpha parts of
   `under`. Adding 127 before dividing rounds to the nearest whole number. */
static inline uint32_t mix(uint32_t over, uint32_t under, uint32_t alpha) {
    return (over * alpha + under * (255 - alpha) + 127) / 255;
}

/* `over` on top of `under`, with `alpha` from 0 (only under) to 255 (only over). */
static uint32_t blend(uint32_t over, uint32_t under, uint32_t alpha) {
    if (alpha == 255) return over & 0xFFFFFF;
    if (alpha == 0) return under;
    return mix(over >> 16 & 0xFF, under >> 16 & 0xFF, alpha) << 16 |
           mix(over >> 8 & 0xFF, under >> 8 & 0xFF, alpha) << 8 |
           mix(over & 0xFF, under & 0xFF, alpha);
}

void gfx_fill_alpha(struct canvas *c, int x, int y, int w, int h, uint32_t colour, int alpha) {
    if (!clip(c, &x, &y, &w, &h)) return;
    for (int row = y; row < y + h; row++) {
        uint32_t *p = c->pixels + (size_t)row * c->pitch + x;
        for (int i = 0; i < w; i++) p[i] = blend(colour, p[i], (uint32_t)alpha);
    }
}

/* Scaling by "nearest neighbour": for each pixel we draw, take the source
   pixel that lands there. Pixel (i, j) of the w x h result comes from
   (i * width / w, j * height / h) of the picture. */
void gfx_image(struct canvas *to, int x, int y, int w, int h, const struct canvas *from) {
    if (w <= 0 || h <= 0) return;
    int cx = x, cy = y, cw = w, ch = h;
    if (!clip(to, &cx, &cy, &cw, &ch)) return;
    for (int row = cy; row < cy + ch; row++) {
        const uint32_t *source = from->pixels +
            (size_t)((int64_t)(row - y) * from->height / h) * from->pitch;
        uint32_t *p = to->pixels + (size_t)row * to->pitch;
        for (int col = cx; col < cx + cw; col++) {
            uint32_t pixel = source[(int64_t)(col - x) * from->width / w];
            p[col] = blend(pixel, p[col], pixel >> 24);
        }
    }
}

/* ---- The screen --------------------------------------------------------- */

void gfx_init(struct limine_framebuffer *fb) {
    if (fb->bpp != 32) return;                  /* we only draw 32-bit pixels */
    screen.pixels = fb->address;
    screen.width = (int)fb->width;
    screen.height = (int)fb->height;
    screen.pitch = (int)(fb->pitch / 4);        /* Limine gives it in bytes */
    have_screen = true;
}

/* The system's name, and what it is doing, on the whole screen. */
static void draw_splash(const char *note) {
    const char *name = "INOS";
    int scale = screen.height >= 600 ? 6 : 3;
    int y = (screen.height - GFX_TEXT_H * scale) / 2 - GFX_TEXT_H;
    gfx_fill(&screen, 0, 0, screen.width, screen.height, RGB(16, 24, 39));       /* Midnight, as user/lib/theme.c */
    gfx_text(&screen, (screen.width - gfx_text_width(name, scale)) / 2, y, name, RGB(237, 242, 250), scale);
    int wide = gfx_text_width(name, scale), left = (screen.width - wide) / 2;
    for (int i = 0; i < wide; i++) {            /* from Aurora Blue to Violet */
        gfx_fill(&screen, left + i, y + GFX_TEXT_H * scale, 1, scale, RGB(71 + 65 * i / wide, 139 - 21 * i / wide, 222 - 5 * i / wide));
    }
    gfx_text(&screen, (screen.width - gfx_text_width(note, 1)) / 2, y + GFX_TEXT_H * (scale + 1), note,
             RGB(163, 180, 207), 1);
}

void gfx_boot_splash(void) {
    if (have_screen) draw_splash("Starting...");
}

void gfx_going_down(const char *note) {
    const char *before = __atomic_exchange_n(&going_down, note, __ATOMIC_ACQ_REL);
    /* Not going down after all: the text console was waiting for this. */
    if (before && note == NULL && !__atomic_load_n(&in_use, __ATOMIC_ACQUIRE) && !dark) console_pause(false);
}

void gfx_wait_gone(void) {
    if (__atomic_load_n(&going_down, __ATOMIC_ACQUIRE) == NULL) return;
    for (int i = 0; i < 100 && __atomic_load_n(&in_use, __ATOMIC_ACQUIRE); i++) thread_sleep(10);
}

void gfx_dark(bool on) {
    if (!have_screen || stopped) return;
    if (on) {
        console_pause(true);
        dark = true;
        gfx_fill(&screen, 0, 0, screen.width, screen.height, 0);
        return;
    }
    dark = false;
    if (__atomic_load_n(&in_use, __ATOMIC_ACQUIRE)) gfx_present_all();
    else console_pause(false);
}

void gfx_stop(void) {
    __atomic_store_n(&stopped, true, __ATOMIC_RELEASE);
}

bool gfx_write_combining(void) {
    if (!have_screen) return false;
    uint64_t bytes = (uint64_t)screen.pitch * 4 * (uint64_t)screen.height;
    return vmm_set_caching((uint64_t)screen.pixels, bytes, PTE_WRITE_COMBINING);
}

void gfx_info(void) {
    if (!have_screen) {
        kprintf("No screen.\n");
        return;
    }
    int64_t mode = vmm_caching((uint64_t)screen.pixels);
    const char *name = mode == (int64_t)PTE_WRITE_COMBINING ? "write-combining"
                     : mode == (int64_t)PTE_NO_CACHE ? "uncached"
                     : mode == 0 ? "write-back (the MTRRs may still make it uncached)" : "unknown";
    kprintf("Screen: %dx%d, 32 bits per pixel, %d bytes per row, at %p\n",
            screen.width, screen.height, screen.pitch * 4, (void *)screen.pixels);
    kprintf("Caching: %s\n", name);
}

bool gfx_screen_size(int *width, int *height) {
    *width = screen.width;
    *height = screen.height;
    return have_screen;
}

bool gfx_begin_with(uint32_t *pixels) {
    if (!have_screen || __atomic_exchange_n(&in_use, true, __ATOMIC_ACQUIRE)) return false;
    /* No gaps between rows in RAM. */
    back = (struct canvas){ pixels, screen.width, screen.height, screen.width };
    console_pause(true);
    return true;
}

struct canvas *gfx_begin(void) {
    static uint32_t *own;                       /* made the first time, then kept */
    if (!have_screen) return NULL;
    if (__atomic_load_n(&own, __ATOMIC_ACQUIRE) == NULL) {
        uint32_t *made = kmalloc((size_t)screen.width * screen.height * 4), *none = NULL;
        if (made == NULL) return NULL;
        if (!__atomic_compare_exchange_n(&own, &none, made, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            kfree(made);                        /* someone else just made it */
        }
    }
    return gfx_begin_with(own) ? &back : NULL;
}

/* Draw the part of the arrow that lies inside the rectangle, on the screen. */
static void draw_cursor_in(int x, int y, int w, int h) {
    if (!cursor_visible || stopped || dark) return;
    for (int row = 0; row < CURSOR_H; row++) {
        int sy = cursor_y + row;
        if (sy < y || sy >= y + h || sy >= screen.height) continue;
        for (int col = 0; col < CURSOR_W; col++) {
            int sx = cursor_x + col;
            char p = arrow[row][col];
            if (p == ' ' || sx < x || sx >= x + w || sx >= screen.width) continue;
            screen.pixels[(size_t)sy * screen.pitch + sx] = p == 'X' ? 0x000000 : 0xFFFFFF;
        }
    }
}

void gfx_present(int x, int y, int w, int h) {
    if (stopped || dark || !clip(&back, &x, &y, &w, &h)) return;
    for (int row = y; row < y + h; row++) {
        copy_pixels(screen.pixels + (size_t)row * screen.pitch + x,
                    back.pixels + (size_t)row * back.pitch + x, (size_t)w);
    }
    draw_cursor_in(x, y, w, h);                 /* the copy wiped it out there */
}

void gfx_cursor(int x, int y, bool visible) {
    if (x == cursor_x && y == cursor_y && visible == cursor_visible) return;
    int old_x = cursor_x, old_y = cursor_y;
    bool was_visible = cursor_visible;
    cursor_x = x;
    cursor_y = y;
    cursor_visible = visible;
    if (was_visible) gfx_present(old_x, old_y, CURSOR_W, CURSOR_H);   /* wipe it there */
    draw_cursor_in(x, y, CURSOR_W, CURSOR_H);
}

void gfx_present_all(void) {
    gfx_present(0, 0, back.width, back.height);
}

void gfx_end(void) {
    const char *note = __atomic_load_n(&going_down, __ATOMIC_ACQUIRE);
    cursor_visible = false;
    if (dark) { }                               /* gfx_dark does it later */
    else if (note == NULL) console_pause(false);     /* it draws all its text again */
    else if (!stopped) draw_splash(note);
    __atomic_store_n(&in_use, false, __ATOMIC_RELEASE);
}
