/* Icons, by name: NAME-16.bmp, NAME-32.bmp and NAME-48.bmp in /icons, made by
   tools/make_icons.py; or else the icon of the app with that name (apps.h). */
#pragma once
#include <stdbool.h>
#include "canvas.h"

/* `size` is 16, 32 or 48. A name that has no icon gets the one that stands
   for any program. Each file is read once. */
void icon_draw(struct canvas *on, int x, int y, int size, const char *name);

/* Is there one with this name? */
bool icon_known(const char *name);

/* The name of the icon for a file or folder with this name. */
struct stat;
const char *icon_for_file(const char *name, const struct stat *st);
