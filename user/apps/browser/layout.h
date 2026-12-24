/* Where each piece of a page goes, for a width; and drawing that. */
#pragma once
#include <stdbool.h>
#include "canvas.h"
#include "html.h"

struct layout {
    struct box *boxes;                  /* from the top of the page to its end */
    int count, room;
    int size;                           /* of plain text, in pixels */
    int height;                         /* of the whole page, with the edge around it */
    int *places;                        /* how far down each of the page's places is */
    bool full;                          /* there was not enough memory for the rest */
};

/* Makes pictures smaller that are too wide. */
void layout_make(struct layout *l, struct page *page, int width, int size);
void layout_free(struct layout *l);
/* Draw what is from `top` on. */
void layout_draw(const struct layout *l, const struct page *page, struct canvas *c, int top);
/* The number of the link at a point of the page, or -1. */
int layout_link(const struct layout *l, const struct page *page, int x, int y);
/* What is at `y` of the page: `down` pixels from where a piece starts. And
   where that is, after the page was laid out again. */
struct spot { int piece, down; };
struct spot layout_spot(const struct layout *l, int y);
int layout_find(const struct layout *l, struct spot spot);
/* How far down the place `name` is, or -1. */
int layout_place(const struct layout *l, const struct page *page, const char *name);
