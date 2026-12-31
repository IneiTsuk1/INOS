#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "inos/abi.h"

/* The graphics card, whatever driver it has. The driver fills in a struct gpu and
   adds it; gfx.c uses it for as long as a display server has the screen, and does
   not know which card it is.

   A card is switched on only for that long. The rest of the time, and on a machine
   without a card we know, the screen is the framebuffer that the firmware set up,
   which the text console, the start picture and a panic draw on. So every driver
   must be able to give that back at once: `stop`. */

struct gpu_rect { int x, y, w, h; };

/* The pointer's picture: a square of this many pixels, 0xAARRGGBB. */
#define GPU_POINTER 64

struct gpu;

struct gpu_ops {
    /* Switch it on, and say what size its monitor likes best. The screen still shows
       the firmware's framebuffer. May sleep. False: it does not work. */
    bool (*start)(struct gpu *g, int *width, int *height);

    /* Show this picture from now on: width x height pixels, 0x00RRGGBB, one row right
       after the other, in memory in one piece at `phys`. It stays until `stop`. May sleep. */
    bool (*show)(struct gpu *g, uint64_t phys, int width, int height, const uint32_t *pointer);

    /* These parts of the picture (all inside it) changed: show them, all in one go. When
       this returns, the picture may be drawn in again. May sleep. */
    bool (*update)(struct gpu *g, const struct gpu_rect *parts, int count);

    /* Only if `draws`: do these, in this order. drawing.c has checked them: every picture is
       there, and every part inside what it is a part of. The picture given to `show` is
       only the memory that DRAW_UPLOAD takes pixels from. After `show`, there is no picture yet, and
       the screen shows what it showed. When it returns, that memory may be written again. False: it
       failed; if `draws` is false now, all but this still works. May sleep. */
    bool (*draw)(struct gpu *g, const struct display_draw *commands, int count);

    /* The pointer: the card draws it over the picture. May sleep. */
    void (*pointer)(struct gpu *g, int x, int y, bool visible);

    /* The monitor is black, or shows the picture again. May sleep. */
    bool (*blank)(struct gpu *g, bool on);

    /* Back to the firmware's framebuffer. The card knows no picture any more. Never
       sleeps, and does no harm if it was off. */
    void (*stop)(struct gpu *g);

    /* The same for a kernel that halts: takes no lock, frees nothing. */
    void (*halt)(struct gpu *g);
};

struct gpu {
    const char *model;              /* for people */
    const struct gpu_ops *ops;
    void *driver;                   /* the driver's own */
    bool draws;                     /* it can `draw`: known from `start` on */
    bool lost;                      /* gpu_lost: as if there were none */
};

/* ---- For drivers ---- */

/* The card works, and `g` stays where it is. False if there is one already. */
bool gpu_add(struct gpu *g);
/* It was cut off, for good. The driver has called its own `stop`. */
void gpu_lost(struct gpu *g);

/* ---- For gfx.c: the card, or NULL ---- */
struct gpu *gpu_get(void);
