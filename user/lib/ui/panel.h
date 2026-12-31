/* The desktop's panels: the icons on the wallpaper, the bar at the top, the dock,
   the launcher and others (user/desktop/icons.c, topbar.c, dock.c, launcher.c ...). A panel is like a window (window_map,
   window_update, window_resize and window_event work on it), but it has no
   frame, and the display server puts glass under it (not under the icons). Its pixels have alpha:
   call canvas_keep_alpha first. They show from the next window_update, also
   after window_resize.

   Only root's programs and those of the user whose desktop it is may use
   this. Unlike the rest of the window calls, it may change with the desktop
   (docs/gui-api.md). */
#pragma once
#include "display_protocol.h"
#include "gui.h"

/* `which`: PANEL_BAR, PANEL_DOCK ... (display_protocol.h); there is one of each.
   The first `clear_rows` rows have no glass, and the mouse goes through
   them. The number of the window, or -1. */
int panel_open(int which, int width, int height, int clear_rows);

/* Ask the display server something: any message from DISPLAY_LIST on. `each`
   gets the answers, and *m becomes the DISPLAY_DONE. 0, or -1 (errno). */
int panel_ask(int window, struct display_message *m, void (*each)(const struct display_message *, void *), void *context);
