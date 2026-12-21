/* Windows on the desktop for user programs (step 56): the system calls,
   and a few drawing functions that work on a picture in the program's
   own memory. The program draws its whole picture, then hands it to the
   kernel with window_draw. */
#pragma once
#include "syscall.h"
#include "../src/font8x8_basic.h"     /* the same 8x8 font as the kernel */

#define RGB(r, g, b) ((uint32_t)(r) << 16 | (uint32_t)(g) << 8 | (uint32_t)(b))

/* What window_event gives; the kernel's struct window_event is the same. */
#define EVENT_KEY   1               /* a key was pressed: `key`              */
#define EVENT_MOUSE 2               /* moved, or a button changed: x, y, buttons */
#define EVENT_CLOSE 3               /* the close box: time to end            */
#define MOUSE_LEFT  1
#define MOUSE_RIGHT 2

struct window_event {
    int type;
    int key;
    int x, y;                       /* inside the drawing area: 0,0 is its top left */
    int buttons;
};

/* Open a window with a drawing area of width x height pixels. Returns its
   number, or -1 (the desktop is not running). Ending the program closes it. */
static inline int window_open(int width, int height, const char *title) {
    return (int)syscall3(SYS_WINDOW, (uint64_t)width, (uint64_t)height, (uint64_t)title);
}

/* Show `pixels` (width x height of them, row after row) in the window. */
static inline int window_draw(int window, const uint32_t *pixels) {
    return (int)syscall2(SYS_DRAW, (uint64_t)window, (uint64_t)pixels);
}

/* Wait up to `ms` milliseconds for an event. 1: *e holds one; 0: none came. */
static inline int window_event(int window, struct window_event *e, uint64_t ms) {
    return (int)syscall3(SYS_EVENT, (uint64_t)window, (uint64_t)e, ms);
}

/* ---- Drawing on a picture in our own memory -------------------------------- */

struct picture {
    uint32_t *pixels;
    int width, height;
};

static inline void fill(struct picture *p, int x, int y, int w, int h, uint32_t colour) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > p->width)  w = p->width - x;
    if (y + h > p->height) h = p->height - y;
    for (int row = y; row < y + h; row++) {
        for (int col = x; col < x + w; col++) p->pixels[row * p->width + col] = colour;
    }
}

/* A filled circle: for each row, the widest span inside it. */
static inline void disc(struct picture *p, int cx, int cy, int r, uint32_t colour) {
    for (int dy = -r; dy <= r; dy++) {
        int dx = 0;
        while ((dx + 1) * (dx + 1) + dy * dy <= r * r) dx++;
        fill(p, cx - dx, cy + dy, 2 * dx + 1, 1, colour);
    }
}

/* A thick line: a disc at every point of Bresenham's line. */
static inline void stroke(struct picture *p, int x0, int y0, int x1, int y1, int r, uint32_t colour) {
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
    int error = dx + dy;
    for (;;) {
        disc(p, x0, y0, r, colour);
        if (x0 == x1 && y0 == y1) break;
        int twice = 2 * error;
        if (twice >= dy) { error += dy; x0 += sx; }
        if (twice <= dx) { error += dx; y0 += sy; }
    }
}

static inline void text(struct picture *p, int x, int y, const char *s, uint32_t colour) {
    for (; *s; s++, x += 8) {
        const uint8_t *glyph = (const uint8_t *)font8x8_basic[(uint8_t)*s & 0x7F];
        for (int gy = 0; gy < 8; gy++) {
            for (int gx = 0; gx < 8; gx++) {
                if ((glyph[gy] >> gx) & 1) fill(p, x + gx, y + gy, 1, 1, colour);
            }
        }
    }
}

/* clang may turn our loops into calls to memset and memcpy, even with
   -ffreestanding. User programs have no C library, so here they are. */
void *memset(void *to, int value, unsigned long count) {
    /* 8 bytes per step, then the last 0-7 (like the kernel's, in string.c). */
    void *t = to;
    unsigned long pattern = 0x0101010101010101ul * (unsigned char)value;
    unsigned long words = count / 8, bytes = count % 8;
    __asm__ volatile ("rep stosq" : "+D"(t), "+c"(words) : "a"(pattern) : "memory");
    __asm__ volatile ("rep stosb" : "+D"(t), "+c"(bytes) : "a"(pattern) : "memory");
    return to;
}

void *memcpy(void *to, const void *from, unsigned long count) {
    void *t = to;
    unsigned long words = count / 8, bytes = count % 8;
    __asm__ volatile ("rep movsq" : "+D"(t), "+S"(from), "+c"(words) : : "memory");
    __asm__ volatile ("rep movsb" : "+D"(t), "+S"(from), "+c"(bytes) : : "memory");
    return to;
}
