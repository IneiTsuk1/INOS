/* Windows on the desktop for user programs (step 56): their events, and a
   few drawing functions that work on a picture in the program's own
   memory. The program draws its whole picture, then shows it with
   window_draw. */
#pragma once
#include "libc.h"
#include "../../../kernel/drivers/console/font8x16.h"        /* the same 8x16 font as the kernel (item 64) */

#define RGB(r, g, b) ((uint32_t)(r) << 16 | (uint32_t)(g) << 8 | (uint32_t)(b))

/* What window_event gives. More may come: a program must ignore those it
   does not know (docs/gui-api.md). */
#define EVENT_KEY   1               /* a key was pressed: `key`              */
#define EVENT_MOUSE 2               /* moved, or a button changed: x, y, buttons */
#define EVENT_CLOSE 3               /* the close box: time to end            */
#define EVENT_RESIZE 4              /* an edge or corner was let go: x, y are the new
                                       width and height; call window_resize to take it */
#define EVENT_FOCUS 5               /* key 1: our window gets the keys now; 0: no more */
#define EVENT_WHEEL 6               /* the mouse wheel turned over our window, which may
                                       not have the keys: x, y, and `wheel` steps, positive
                                       towards the hand (down) */
#define EVENT_PASTE 7               /* what clipboard_ask asked for: clipboard_take it.
                                       key 1: files to move (clipboard_cut) */
/* Something is dragged over our window (`kind`: DRAG_TEXT, DRAG_FILES ...),
   which need not have the keys. EVENT_DRAG: it is at x, y; answer with
   drag_accept. EVENT_DRAG_LEAVE: it is no longer over us. EVENT_DROP: it
   was let go at x, y; drag_take gives it. */
#define EVENT_DRAG       8
#define EVENT_DRAG_LEAVE 9
#define EVENT_DROP       10
#define EVENT_DRAG_END   11         /* what we dragged (drag_start) has ended; key 1: a
                                       window got it, 0: none did. Then `kind` is what it was
                                       if the button was let go, and 0 if Esc ended it */
#define EVENT_FRAME      12         /* what window_frame asked for: time to draw */
#define EVENT_THEME      13         /* the user chose other colours: theme() has them, so
                                       draw everything again */
#define MOUSE_LEFT   1
#define MOUSE_RIGHT  2
#define MOUSE_MIDDLE 4

/* `key` is a character, a control code (Ctrl+A is 1), or one of these, as
   the kernel's keyboard.h gives them. */
#define KEY_UP     0x80             /* as the kernel's keyboard.h gives them */
#define KEY_DOWN   0x81
#define KEY_LEFT   0x82
#define KEY_RIGHT  0x83
#define KEY_HOME   0x84
#define KEY_END    0x85
#define KEY_DELETE 0x86
#define KEY_PAGE_UP   0x87
#define KEY_PAGE_DOWN 0x88
#define KEY_MENU      0x89        /* the Windows key: the desktop keeps it */
#define KEY_F2        0x8A
#define KEY_F5        0x8B

struct window_event {
    int type;
    int key;
    int x, y;                       /* inside the drawing area: 0,0 is its top left */
    int buttons;
    int wheel;
    int modifiers;                  /* held: INPUT_SHIFT, INPUT_CTRL, INPUT_ALT ... (inos/abi.h) */
    int kind;                       /* EVENT_DRAG, EVENT_DROP, EVENT_DRAG_END: DRAG_TEXT ... */
};

/* window_open(width, height, title), window_draw(window, pixels) and
   window_event(window, event, ms) are in the C library (inos.h): open a
   window (or -1 if the desktop is not running), show a whole picture in
   it, and wait up to ms milliseconds for an event (1: one came, 0: none).
   Faster (item 62): window_map gives the window's own pixels to draw in,
   and window_update shows the part that changed, with no copy. */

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

/* Text in the 8x16 font: each character is 8 pixels wide, a line 16 high. */
#define TEXT_H 16
static inline void text(struct picture *p, int x, int y, const char *s, uint32_t colour) {
    for (; *s; s++, x += 8) {
        const uint8_t *glyph = font8x16[(uint8_t)*s < 128 ? (uint8_t)*s : '?'];
        for (int gy = 0; gy < TEXT_H; gy++) {
            int row = y + gy;
            if (row < 0 || row >= p->height) continue;
            for (int gx = 0; gx < 8; gx++) {
                int col = x + gx;
                if ((glyph[gy] << gx) & 0x80 && col >= 0 && col < p->width) p->pixels[row * p->width + col] = colour;
            }
        }
    }
}

/* clang may turn our loops into calls to memset and memcpy, even with
   -ffreestanding: the C library (user/lib) has them. */
