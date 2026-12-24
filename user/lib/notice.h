/* How a notification looks, for the panels that show them: quick settings
   and the one that pops up. */
#pragma once
#include <stdbool.h>
#include "canvas.h"
#include "display_protocol.h"

#define NOTICE_H 62

/* One of the answers to DISPLAY_NOTICES, on glass. `lit`: the pointer is on it. */
void notice_draw(struct canvas *on, int x, int y, int width, const struct display_message *notice, bool lit);
