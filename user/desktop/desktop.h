/* The display server (/bin/desktop): the session manager (user/session.c)
   lends it the screen, the keyboard and the mouse, and runs it as the user
   who logged in. It manages every program's windows, and draws them all. It also
   draws the taskbar and the start menu, until those are programs of their
   own (docs/gui.md).

     main.c      starting, waiting for something to happen, stopping
     clients.c   the programs' channels: display_protocol.h
     windows.c   the pile of windows, and which one has the keys
     compose.c   what changed on the screen, and drawing it again
     input.c     the mouse and the keyboard
     shell.c     the taskbar, the start menu, and starting programs

   One thread, which never waits for a program: a program that hangs only
   stops its own window. */
#pragma once
#include "libc.h"
#include "gui.h"
#include "canvas.h"
#include "display_protocol.h"
#include "font.h"
#include "theme.h"

#define TITLE_H    24               /* the title bar, above the drawing area   */
#define BORDER     3                /* the frame on the other three sides      */
#define SHADOW     6                /* how far the shadow reaches right and down */
#define BOX_SIZE   16               /* the title bar's boxes */
#define BOX_GAP    5                /* between them, and from the edge */
#define GRIP       14               /* the resize corner, bottom right */
#define MIN_W      120              /* the smallest drawing area a resize gives */
#define MIN_H      48
#define TOP_BAR    28               /* the bar along the top of the desktop    */

struct rect { int x, y, w, h; };

/* Text in the middle of a line `h` high. (compose.c) */
void draw_text(struct canvas *on, int x, int y, int width, int h, const char *text, uint32_t colour);
int text_width(const char *text);

struct rect rect_union(struct rect a, struct rect b);
bool rect_overlaps(struct rect a, struct rect b);
bool rect_contains(struct rect outer, struct rect inner);
bool rect_has(struct rect r, int x, int y);

/* ---- windows.c ------------------------------------------------------------------- */

#define EVENT_QUEUE 64

struct window {
    int id;
    int channel;                    /* to its program */
    char title[64];
    int x, y;                       /* the frame's top left corner, on the screen */
    struct canvas content;          /* the drawing area: memory shared with the program */
    bool resizable, minimised;
    bool opened;                    /* its program had our answer: events may follow */
    bool close_sent;
    struct window_event events[EVENT_QUEUE];    /* not sent yet: the program is behind */
    int event_count;
    struct window *owner;           /* a dialog: the window it belongs to, just below it */
    struct window *next;            /* the window just above this one */
};

extern struct window *bottom;       /* the pile, bottom window first */
extern struct window *focus;        /* the top one that is not minimised: it has the keys */

struct rect frame_rect(const struct window *w);
struct rect content_rect(const struct window *w);
struct rect close_box(const struct window *w);
struct rect minimise_box(const struct window *w);
struct rect grip_rect(const struct window *w);

/* A new window with these pixels, which are now the window's. NULL if out
   of memory. */
struct window *window_add(int channel, const struct display_message *open, uint32_t *pixels);
void window_remove(struct window *w);           /* takes it off the screen and frees it */
struct window *window_with_id(int id);
struct window *window_with_title(const char *title);
struct window *window_at(int x, int y);         /* the top one there, or NULL */
struct window *dialog_of(const struct window *w);      /* or NULL. While there is one, it has the keys */
struct window *window_root(struct window *w);          /* itself, or whose dialog it is */
/* Both of these take its dialogs, or its owner, along. */
void raise_window(struct window *w);
void set_minimised(struct window *w, bool minimised);
void move_window(struct window *w, int x, int y);
void replace_pixels(struct window *w, uint32_t *pixels, int width, int height);
/* Ask its program for a new size. False if it cannot be resized. */
bool request_resize(struct window *w, int width, int height);

/* ---- clients.c ------------------------------------------------------------------- */

#define MAX_CLIENTS 24              /* channels: a program may have 32 files open */

bool clients_start(int channel);    /* where they connect: listening already */
/* Fill in what to wait for: how many entries. Then act on what came. */
int clients_poll(struct pollfd *fds);
void clients_handle(const struct pollfd *fds, int count);
void send_event(struct window *w, struct window_event e);
void send_close(struct window *w);

/* ---- clipboard.c ----------------------------------------------------------------- */

bool clipboard_put(int fd, int bytes);  /* what a program sent; false: it may not be used */
int clipboard_get(int *bytes);          /* the memory to send (ours), or -1: it is empty */

/* ---- compose.c ------------------------------------------------------------------- */

extern struct canvas screen;        /* the picture that display_present shows */
extern struct rect outline;         /* while a corner is dragged (w 0: none) */

bool compose_start(int display, const struct display_info *info);
void add_damage(int x, int y, int w, int h);
void damage_rect(struct rect r);
void damage_window(const struct window *w);     /* with its shadow */
void damage_frame(const struct window *w);      /* its title bar and borders only */
void damage_outline(void);
bool have_damage(void);
void compose_all(void);             /* draw every damaged part, and show it */
int stats_line(int line, char *out, size_t size);   /* 0: there is no such line */

/* ---- input.c ---------------------------------------------------------------------- */

void handle_input(const struct input_event *e);
void input_forget(const struct window *w);      /* it is going: let go of it */

/* ---- shell.c ---------------------------------------------------------------------- */

void shell_start(bool after_crash);
void draw_shell(struct canvas *on, int ox, int oy, bool bar);
void draw_menu(struct canvas *on, int ox, int oy, struct rect r);
void damage_bar(void);
bool menu_is_open(void);
void menu_key(int key);
/* The menu's share of the mouse: true if no window may see it. `busy`: a
   window has the mouse. */
bool menu_mouse(int x, int y, int buttons, bool pressed, bool busy);
void click_taskbar(int x, int y);
/* Programs that ended, and a notice whose time is up: when to call it
   next, in ms, or -1. */
int shell_tick(void);

/* ---- main.c ------------------------------------------------------------------------ */

int64_t now_us(void);
void desktop_quit(int code);        /* close every window, then end with this exit code */
extern bool login_screen;           /* only the login window: no taskbar, no menu, no boxes */
