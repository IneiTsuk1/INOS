/* The light: what colour a pixel has. For render.c. */
#pragma once
#include "render.h"

struct shadow_map {
    const float *near;                  /* size x size: how near to the sun, 0 to 1; NULL: no shadows */
    int size;
    struct v3 right, up;                /* on the picture, at right angles to view.light */
};

void shade_begin(void);                 /* makes the tables, the first time */

/* Four pixels of something: where it is, its normal (of any length), colour and own light. */
struct f43 shade_surface(const struct view *v, const struct quality *q, const struct shadow_map *s,
                         struct f43 at, struct f43 normal, struct f43 colour, f4 glow, struct f43 look, f4 distance);
/* Four where there is nothing: the sky, or the sea. `look` is where they look, of length 1. */
struct f43 shade_nothing(const struct view *v, const struct quality *q, struct f43 look);
/* From light to what a monitor shows, 0 to 255. */
struct f43 shade_expose(struct f43 light);
