#pragma once
#include <stdint.h>
#include "inos/abi.h"

/* What a display server has the graphics card draw (display_draw). The same for every card:
   each command is checked here, against the sizes of the screen and of the pictures. The card's
   driver (gpu.h) gets only what makes sense. */

/* A new picture shows, of this size: the card has no pictures of its own any more. */
void drawing_begin(int width, int height);

/* As display_draw in display.h. */
int64_t drawing_do(const struct display_draw *commands, int count);
