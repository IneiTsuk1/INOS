#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "inos/abi.h"

/* What a display server has the graphics card draw (display_draw). The same for every card:
   each command is checked here, against the sizes of the screen and of the pictures. The card's
   driver (gpu.h) gets only what makes sense. */

/* A new picture shows, of this size: the card has no pictures of its own any more. */
void drawing_begin(int width, int height);

/* As display_draw in display.h. */
int64_t drawing_do(const struct display_draw *commands, int count);

/* ---- For the drivers of cards that draw ---- */

/* Glass as user/desktop/desktop/glass.c draws it: squares of so many pixels, each mixed with three on every side, twice. */
#define GLASS_STEP 4

/* A card may say "done" and have drawn something else. So a driver has it do these first, in the top left corner of
   a picture that does not show, and looks at that. One of each kind that needs no picture. */
#define DRAWING_TRIAL 5
#define DRAWING_TRIAL_SIZE 32           /* a square of so many pixels */
extern const struct display_draw drawing_trial[DRAWING_TRIAL];
/* `pitch`: pixels from row to row. False: it says in the log what is wrong. */
bool drawing_trial_right(const uint32_t *pixels, uint32_t pitch, const char *card);
