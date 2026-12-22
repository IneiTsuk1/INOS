#pragma once
#include <stdbool.h>
#include "gfx.h"

/* The desktop: a window manager and compositor (step 55). It runs in a
   thread of its own, owns the screen, and draws the windows on top of a
   wallpaper. The shell moves into a "Terminal" window. */

struct window;

/* Start the desktop. False if it runs already or the screen is taken. The
   terminal opens on top, or with `show_terminal` false (booting to the
   desktop) minimised: its taskbar button and the start menu show it. */
bool wm_start(bool show_terminal);

/* Ask the desktop to stop: it closes its windows and gives the screen
   back to the text console. */
void wm_stop(void);

bool wm_running(void);

/* Open a window whose drawing area (inside the frame) is width x height
   pixels, with its frame's top left corner at (x, y), or where the desktop
   chooses if x is negative. NULL if the desktop is not running or there is
   no memory. The window starts all white. */
struct window *wm_open(const char *title, int x, int y, int width, int height);

/* The window's drawing area. Draw on it, then call wm_show. */
struct canvas *wm_canvas(struct window *w);

/* "I have drawn something new": the compositor shows it on its next frame. */
void wm_show(struct window *w);

/* Has someone clicked the window's close box? */
bool wm_close_requested(struct window *w);

/* Close the window. Never waits: the compositor takes it off the screen
   and frees it on its next frame. Do not use `w` afterwards. */
void wm_close(struct window *w);

/* Print the windows, from the bottom one to the top one. */
void wm_list(void);

/* ---- Programs' windows: shared buffers (item 62) ---------------------------
   A program's window keeps its pixels in whole pages that the program can
   map (mmap of the window's descriptor, MAP_SHARED) and draw in directly;
   it then says which part changed, and the compositor copies only that.
   WINDOW_RESIZABLE gives it a resize corner: the program is told the new
   size with EVENT_RESIZE, and calls wm_resize_content to accept it. */
#define WINDOW_RESIZABLE 1

struct mem_object;

/* Open a program's window, with its pixels in shareable pages. NULL if the
   desktop is not running or there is no memory. */
struct window *wm_open_shared(const char *title, int width, int height, unsigned flags);

/* The window's pixels as a memory object to map, with a new reference;
   NULL for a window whose pixels are not shareable. */
struct mem_object *wm_object(struct window *w);

/* Hold the window's pixels still (no resize can swap them) while copying
   into them, as the draw system call does. */
void wm_lock_content(struct window *w);
void wm_unlock_content(struct window *w);

/* "This part of the drawing area changed": the compositor shows it. */
void wm_show_part(struct window *w, int x, int y, int width, int height);

/* Give a program's window a drawing area of width x height pixels: new
   pages (what fits of the old picture is copied, the rest is white), and
   a new memory object, so the program maps the window again. The old
   pages stay valid for whoever still maps them. False if out of memory. */
bool wm_resize_content(struct window *w, int width, int height);

/* ---- Window management (item 63), for the windows command too ------------
   Each takes a window's number (as wm_list shows it); false if there is
   no such window or it cannot do that. Resizing a program's window asks
   the program (EVENT_RESIZE); the terminal is resized at once. */
int wm_find(const char *title);        /* a window's number by its title; 0 if none */
bool wm_minimise(int id, bool minimise);
bool wm_raise(int id);
bool wm_move(int id, int x, int y);
bool wm_resize(int id, int width, int height);

/* The compositor's counters (item 61): frames, rectangles, draw time. */
void wm_stats(void);

/* ---- Events, for programs' windows (step 56) ---------------------------
   The same struct is in user/gui.h: the kernel copies it to programs. */
#define EVENT_KEY   1               /* a key: `key` as keyboard_getchar gives it */
#define EVENT_MOUSE 2               /* the mouse moved or a button changed:
                                       x, y inside the drawing area, buttons */
#define EVENT_CLOSE 3               /* the close box was clicked, or the desktop stops */
#define EVENT_RESIZE 4              /* the resize corner was let go: x, y are the
                                       drawing area's new width and height */
#define EVENT_FOCUS 5               /* key 1: the window now gets the keys; 0: no more */

struct window_event {
    int type;
    int key;
    int x, y;
    int buttons;
};

/* Take the window's next event, if it has one. */
bool wm_next_event(struct window *w, struct window_event *e);
