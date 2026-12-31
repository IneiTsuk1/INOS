#include "gfx.h"
#include "console.h"
#include "heap.h"
#include "string.h"
#include "vmm.h"
#include "print.h"
#include "font.h"
#include "thread.h"
#include "gpu.h"
#include "display.h"
#include "inos/errno.h"
#include "memory.h"
#include "mouse.h"
#include "tsc.h"

static struct canvas screen;        /* the framebuffer: what the monitor shows */
static struct canvas back;          /* the back buffer: in RAM, same size     */
static bool have_screen;
static const char *going_down;      /* what gfx_end shows, or NULL           */
static bool in_use;                 /* someone has taken over the screen     */
static struct gpu *card;            /* and it shows the back buffer; or NULL */
static uint64_t card_frames, card_tsc;      /* what it did, for gfx info */
static bool may_draw = true;        /* gfx_allow_drawing                     */
static bool card_drew;              /* what shows was drawn by the card: the back buffer is no picture */
static uint64_t drawn_frames, drawn_tsc;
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
    gfx_fill(&screen, 0, 0, screen.width, screen.height, RGB(16, 24, 39));       /* Midnight, as user/lib/ui/theme.c */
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
        struct gpu *g = __atomic_load_n(&card, __ATOMIC_ACQUIRE);
        if (g) g->ops->blank(g, true);
        gfx_fill(&screen, 0, 0, screen.width, screen.height, 0);
        return;
    }
    struct gpu *g = __atomic_load_n(&card, __ATOMIC_ACQUIRE);
    if (g) g->ops->blank(g, false);
    dark = false;
    if (__atomic_load_n(&in_use, __ATOMIC_ACQUIRE)) gfx_present_all();
    else console_pause(false);
}

void gfx_stop(void) {
    struct gpu *g = __atomic_load_n(&card, __ATOMIC_ACQUIRE);
    if (!__atomic_exchange_n(&stopped, true, __ATOMIC_ACQ_REL) && g) g->ops->halt(g);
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
    struct gpu *known = gpu_get();
    if (known == NULL) {
        kprintf("Graphics card: none that inos knows, so the CPU copies every picture\n");
        return;
    }
    kprintf("Graphics card: %s, ", known->model);
    if (__atomic_load_n(&card, __ATOMIC_ACQUIRE) == NULL) kprintf("off: the text console does not use it\n");
    else kprintf("showing %d x %d pixels, %lu frames, %lu us each\n", back.width, back.height, card_frames,
                 card_frames ? tsc_to_us(card_tsc) / card_frames : 0);
    if (__atomic_load_n(&card, __ATOMIC_ACQUIRE) == NULL) return;
    if (gfx_can_draw()) kprintf("Drawing: by the card, %lu frames, %lu us each\n", drawn_frames,
                                drawn_frames ? tsc_to_us(drawn_tsc) / drawn_frames : 0);
    else kprintf("Drawing: by the CPU%s\n", known->draws ? " (gfx draw off)" : "");
}

bool gfx_screen_size(int *width, int *height) {
    bool other = __atomic_load_n(&in_use, __ATOMIC_ACQUIRE) && back.width > 0;
    *width = other ? back.width : screen.width;
    *height = other ? back.height : screen.height;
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

/* Without a card: the CPU copies. The back buffer can be larger than the screen. */
static void copy_to_screen(int x, int y, int w, int h) {
    if (!clip(&back, &x, &y, &w, &h) || !clip(&screen, &x, &y, &w, &h)) return;
    for (int row = y; row < y + h; row++) {
        copy_pixels(screen.pixels + (size_t)row * screen.pitch + x,
                    back.pixels + (size_t)row * back.pitch + x, (size_t)w);
    }
    draw_cursor_in(x, y, w, h);                 /* the copy wiped it out there */
}

void gfx_card_lost(struct gpu *g) {
    if (!__atomic_compare_exchange_n(&card, &g, NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    kprintf_error("gfx: going on without the graphics card\n");
    if (__atomic_exchange_n(&card_drew, false, __ATOMIC_ACQ_REL)) {
        if (!stopped && !dark) gfx_fill(&screen, 0, 0, screen.width, screen.height, 0);
        display_draw_changed();                 /* it draws everything again, in the back buffer */
    } else if (!stopped && !dark) {
        copy_to_screen(0, 0, back.width, back.height);
    }
}

bool gfx_can_draw(void) {
    struct gpu *g = __atomic_load_n(&card, __ATOMIC_ACQUIRE);
    return g && g->draws && __atomic_load_n(&may_draw, __ATOMIC_ACQUIRE);
}

int64_t gfx_draw(const struct display_draw *commands, int count) {
    struct gpu *g = __atomic_load_n(&card, __ATOMIC_ACQUIRE);
    if (g == NULL || !gfx_can_draw()) return -ENOTSUP;
    if (stopped) return 0;
    uint64_t start = tsc_now();
    if (!g->ops->draw(g, commands, count)) {
        if (!g->draws) return -ENOTSUP;         /* it cannot after all, but shows pictures */
        g->ops->stop(g);
        gfx_card_lost(g);
        return -EIO;
    }
    __atomic_store_n(&card_drew, true, __ATOMIC_RELEASE);
    __atomic_fetch_add(&drawn_tsc, tsc_now() - start, __ATOMIC_RELAXED);
    if (commands[count - 1].what == DRAW_SHOW) __atomic_fetch_add(&drawn_frames, 1, __ATOMIC_RELAXED);
    return 0;
}

bool gfx_allow_drawing(bool yes) {
    struct gpu *g = __atomic_load_n(&card, __ATOMIC_ACQUIRE);
    __atomic_store_n(&may_draw, yes, __ATOMIC_RELEASE);
    if (g && g->draws) display_draw_changed();
    return g && g->draws;
}

void gfx_present_parts(const struct gpu_rect *parts, int count) {
    if (stopped || dark) return;
    struct gpu *g = __atomic_load_n(&card, __ATOMIC_ACQUIRE);
    if (g == NULL) {
        for (int i = 0; i < count; i++) copy_to_screen(parts[i].x, parts[i].y, parts[i].w, parts[i].h);
        return;
    }
    struct gpu_rect inside[GFX_MAX_PARTS];
    int n = 0;
    for (int i = 0; i < count && n < GFX_MAX_PARTS; i++) {
        inside[n] = parts[i];
        if (clip(&back, &inside[n].x, &inside[n].y, &inside[n].w, &inside[n].h)) n++;
    }
    if (n == 0) return;
    __atomic_store_n(&card_drew, false, __ATOMIC_RELEASE);
    uint64_t start = tsc_now();
    if (!g->ops->update(g, inside, n)) {
        g->ops->stop(g);
        gfx_card_lost(g);                       /* until the next one takes the screen */
        return;
    }
    __atomic_fetch_add(&card_tsc, tsc_now() - start, __ATOMIC_RELAXED);
    __atomic_fetch_add(&card_frames, 1, __ATOMIC_RELAXED);
}

void gfx_present(int x, int y, int w, int h) {
    gfx_present_parts(&(struct gpu_rect){ x, y, w, h }, 1);
}

void gfx_cursor(int x, int y, bool visible) {
    if (x == cursor_x && y == cursor_y && visible == cursor_visible) return;
    int old_x = cursor_x, old_y = cursor_y;
    bool was_visible = cursor_visible;
    cursor_x = x;
    cursor_y = y;
    cursor_visible = visible;
    struct gpu *g = __atomic_load_n(&card, __ATOMIC_ACQUIRE);
    if (g) {
        g->ops->pointer(g, x, y, visible);
        return;
    }
    if (was_visible) gfx_present(old_x, old_y, CURSOR_W, CURSOR_H);   /* wipe it there */
    draw_cursor_in(x, y, CURSOR_W, CURSOR_H);
}

/* ---- The graphics card ----------------------------------------------------- */

bool gfx_screen_is_in(uint64_t phys, uint64_t bytes) {
    uint64_t at = (uint64_t)screen.pixels - hhdm_offset;        /* Limine gives it in the direct map */
    return have_screen && phys != 0 && at >= phys && at - phys < bytes;
}

bool gfx_take(int *width, int *height) {
    if (!have_screen || __atomic_exchange_n(&in_use, true, __ATOMIC_ACQUIRE)) return false;
    back = (struct canvas){ 0 };                /* nothing to show yet */
    *width = screen.width;
    *height = screen.height;
    struct gpu *g = gpu_get();
    if (g && g->ops->start(g, width, height)) __atomic_store_n(&card, g, __ATOMIC_RELEASE);
    return true;
}

void gfx_set_picture(uint32_t *pixels, int width, int height) {
    static uint32_t pointer[GPU_POINTER * GPU_POINTER];         /* only whoever has the screen gets here */
    back = (struct canvas){ pixels, width, height, width };
    mouse_set_screen(width, height);
    console_pause(true);
    struct gpu *g = __atomic_load_n(&card, __ATOMIC_ACQUIRE);
    if (g == NULL) return;
    for (int y = 0; y < CURSOR_H; y++) {
        for (int x = 0; x < CURSOR_W; x++) {
            pointer[y * GPU_POINTER + x] = arrow[y][x] == ' ' ? 0 : arrow[y][x] == 'X' ? 0xFF000000 : 0xFFFFFFFF;
        }
    }
    card_frames = card_tsc = drawn_frames = drawn_tsc = 0;
    card_drew = false;
    if (!g->ops->show(g, (uint64_t)pixels - hhdm_offset, width, height, pointer)) {
        g->ops->stop(g);
        gfx_card_lost(g);
    }
}

void gfx_present_all(void) {
    if (__atomic_load_n(&card_drew, __ATOMIC_ACQUIRE)) {        /* the card still has it */
        gfx_draw(&(struct display_draw){ .what = DRAW_SHOW, .x = 0, .y = 0, .width = back.width, .height = back.height }, 1);
        return;
    }
    gfx_present(0, 0, back.width, back.height);
}

void gfx_end(void) {
    const char *note = __atomic_load_n(&going_down, __ATOMIC_ACQUIRE);
    cursor_visible = false;
    if (dark) { }                               /* gfx_dark does it later */
    else if (note == NULL) console_pause(false);     /* it draws all its text again */
    else if (!stopped) draw_splash(note);
    /* Only now, so that the firmware's framebuffer comes back with that on it. */
    struct gpu *g = __atomic_exchange_n(&card, NULL, __ATOMIC_ACQ_REL);
    if (g) g->ops->stop(g);
    card_drew = false;
    back = (struct canvas){ 0 };
    mouse_set_screen(screen.width, screen.height);
    __atomic_store_n(&in_use, false, __ATOMIC_RELEASE);
}
