#include "drawing.h"
#include <stdbool.h>
#include "gfx.h"
#include "inos/errno.h"
#include "mutex.h"
#include "string.h"

#define MOST_PIXELS (64u << 20)         /* in all pictures: 256 MiB of the card's memory */
#define LARGEST 8192                    /* pixels, each way */

static struct {
    struct mutex lock;                  /* over a whole call: one list after the other */
    int width, height;                  /* of the screen */
    struct { uint16_t width, height; } pictures[DRAW_PICTURES + 1];     /* 0: there is none */
    uint32_t pixels;
} drawing;
MUTEX_STATS(drawing, &drawing.lock, "drawing");

static void forget(void) {
    memset(drawing.pictures, 0, sizeof(drawing.pictures));
    drawing.pixels = 0;
}

void drawing_begin(int width, int height) {
    mutex_lock(&drawing.lock);
    drawing.width = width;
    drawing.height = height;
    forget();
    mutex_unlock(&drawing.lock);
}

/* Is it there, and all inside width x height? Nothing here can overflow. */
static bool inside(int x, int y, int w, int h, int width, int height) {
    return x >= 0 && y >= 0 && w > 0 && h > 0 && w <= width && h <= height && x <= width - w && y <= height - h;
}

/* One command, after those before it. 0, or what is wrong with it. */
static int64_t check(const struct display_draw *d) {
    const struct display_rect *r = &(struct display_rect){ d->x, d->y, d->width, d->height };
    int width = 0, height = 0;
    bool on_screen = inside(r->x, r->y, r->width, r->height, drawing.width, drawing.height);
    switch (d->what) {
    case DRAW_FORGET:
        forget();
        return 0;
    case DRAW_NEW: case DRAW_FREE: case DRAW_UPLOAD: case DRAW_PICTURE:
        if (d->picture < 1 || d->picture > DRAW_PICTURES) return -EINVAL;
        width = drawing.pictures[d->picture].width;
        height = drawing.pictures[d->picture].height;
        if ((width == 0) != (d->what == DRAW_NEW)) return -EINVAL;
    }
    switch (d->what) {
    case DRAW_NEW: {
        if (r->width < 1 || r->height < 1 || r->width > LARGEST || r->height > LARGEST) return -EINVAL;
        uint32_t pixels = (uint32_t)r->width * (uint32_t)r->height;
        if (pixels > MOST_PIXELS - drawing.pixels) return -ENOMEM;
        drawing.pixels += pixels;
        drawing.pictures[d->picture].width = (uint16_t)r->width;
        drawing.pictures[d->picture].height = (uint16_t)r->height;
        return 0;
    }
    case DRAW_FREE:
        drawing.pixels -= (uint32_t)width * (uint32_t)height;
        drawing.pictures[d->picture].width = drawing.pictures[d->picture].height = 0;
        return 0;
    case DRAW_UPLOAD: {
        uint64_t end = d->from + (uint64_t)d->pitch * (uint32_t)(r->height - 1) + (uint32_t)r->width;
        return inside(r->x, r->y, r->width, r->height, width, height) && d->pitch >= (uint32_t)r->width &&
               d->pitch <= 2 * LARGEST && end <= (uint64_t)drawing.width * (uint32_t)drawing.height ? 0 : -EINVAL;
    }
    case DRAW_PICTURE:
        return on_screen && inside(d->from_x, d->from_y, r->width, r->height, width, height) ? 0 : -EINVAL;
    case DRAW_FILL: case DRAW_KEEP: case DRAW_BACK: case DRAW_SHOW:
        return on_screen ? 0 : -EINVAL;
    case DRAW_GLASS:                    /* at least one pixel of it on the screen */
        return r->width > 0 && r->height > 0 && r->width <= drawing.width && r->height <= drawing.height &&
               r->x > -r->width && r->y > -r->height && r->x < drawing.width && r->y < drawing.height &&
               2 * (uint64_t)d->radius <= (uint32_t)r->width && 2 * (uint64_t)d->radius <= (uint32_t)r->height ? 0 : -EINVAL;
    }
    return -EINVAL;
}

int64_t drawing_do(const struct display_draw *commands, int count) {
    int64_t wrong = 0, result = 0;
    int good = 0;
    mutex_lock(&drawing.lock);
    if (gfx_can_draw()) {
        while (good < count && (wrong = check(&commands[good])) == 0) good++;
        if (good) result = gfx_draw(commands, good);
        if (result) forget();           /* the card has none any more */
    } else {
        result = -ENOTSUP;
    }
    mutex_unlock(&drawing.lock);
    return result ? result : wrong;
}
