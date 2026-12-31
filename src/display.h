#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "inos/abi.h"

/* The screen, keyboard and mouse, lent to one program: what a display
   server in user space is built on. The program draws in a picture in RAM
   that it maps, says which part to show, and reads keys and mouse
   movements. Like the kernel's own desktop, it holds the whole screen: only
   one of them can have it at a time. When it lets go, or ends for any
   reason, the text console is back. */

struct mem_object;

/* Take the screen, the keyboard and the mouse. 0, or -EBUSY if someone
   has them, -ENODEV if there is no screen, -ENOMEM. */
int64_t display_open(struct display_info *info);

/* Its size, and where the pointer is. */
void display_describe(struct display_info *info);

/* Give them back. Never sleeps. */
void display_close(void);

/* The rest is for whoever has it open. */

/* The picture to draw in, to map: a new reference. */
struct mem_object *display_object(void);

/* Show part of the picture (cut to the screen), and move the pointer. */
void display_present(int x, int y, int width, int height);
/* Several parts, 1 to DISPLAY_SHOW_MAX: all at the same moment, if there is a graphics card. */
void display_show(const struct display_rect *parts, int count);
/* The graphics card draws these, 1 to DISPLAY_DRAW_MAX: 0, or -EINVAL for one that makes no
   sense (those before it are done), -ENOTSUP, -ENOMEM, -EIO. May sleep. */
int64_t display_draw(const struct display_draw *commands, int count);
/* For gfx.c: whether display_draw works has changed. Tell the program. Never sleeps. */
void display_draw_changed(void);
void display_cursor(int x, int y, bool visible);

/* Take up to `count` waiting events. Waits for the first, unless `nonblock`
   (-EAGAIN). How many, or -EINTR if a signal came. */
int64_t display_read(struct input_event *events, int count, bool nonblock);

bool display_has_input(void);
