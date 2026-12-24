/* The icons in /icons: NAME-16.bmp, NAME-32.bmp and NAME-48.bmp, made by
   tools/make_icons.py. */
#pragma once
#include "canvas.h"

/* `size` is 16, 32 or 48. A name that has no icon gets the one that stands
   for any program. Each file is read once. */
void icon_draw(struct canvas *on, int x, int y, int size, const char *name);
