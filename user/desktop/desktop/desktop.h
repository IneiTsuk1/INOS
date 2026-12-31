/* The display server (/bin/desktop): the session manager (user/services/session.c)
   lends it the screen, the keyboard and the mouse, and runs it as the user
   who logged in. It manages every program's windows, and draws them all. The
   bar, the dock and the other panels are programs too, on glass that it draws.

     main.c      starting, waiting for something to happen, stopping
     clients.c   the programs' channels: display_protocol.h
     windows.c   the pile of windows, and which one has the keys
     frames.c    what the desktop draws around a window, and its parts
     compose.c   what changed on the screen, and drawing it again
     card.c      the same by the graphics card, if there is one that can
     input.c     the mouse and the keyboard
     shortcuts.c the desktop's own keys, and the window switcher
     glass.c     blurred glass, and shadows
     animate.c   fading in and out
     wallpaper.c the picture behind everything
     panels.c    the bar, the dock and the other panels
     notices.c   notifications
     drag.c      what is dragged from one window to another
     clipboard.c what was copied
     shell.c     starting programs, and the panels again when they end
     bench.c     how fast all that is drawn

   One thread, which never waits for a program: a program that hangs only
   stops its own window. */
#pragma once
#include "libc.h"
#include "gui.h"
#include "canvas.h"
#include "display_protocol.h"
#include "font.h"
#include "icon.h"
#include "theme.h"

#define TITLE_H    30               /* the title bar, above the drawing area   */
#define BORDER     3                /* the frame on the other three sides      */
#define RADIUS     10               /* of a window's corners */
#define INNER_RADIUS (RADIUS - BORDER)      /* and of its drawing area's, at the bottom */
#define GLASS_RADIUS 10             /* and of the switcher's, */
#define PANEL_RADIUS 16             /* and of the dock's and the launcher's */
#define SHADOW     14               /* how far a shadow reaches, */
#define SHADOW_DOWN 4               /* from this much below what casts it */
#define BOX_SIZE   16               /* the title bar's boxes */
#define BOX_GAP    5                /* between them, and from the edge */
#define GRIP       14               /* the resize corner drawn at the bottom right;
                                       and how far from a corner an edge is that corner */
#define GRAB       4                /* this far outside the frame still holds its edge */
#define MIN_W      120              /* the smallest drawing area a resize gives */
#define MIN_H      48
#define TOP_BAR    28               /* the bar along the top of the desktop    */
#define WORKSPACES 4
#define ICON_NAME  32
#define MAX_GLASS  PANELS           /* over the windows: every panel but the bar, and the switcher */

struct rect { int x, y, w, h; };

/* Text in the middle of a line `h` high. (compose.c) */
void draw_text(struct canvas *on, int x, int y, int width, int h, const char *text, uint32_t colour);
int text_width(const char *text);

struct rect rect_union(struct rect a, struct rect b);
bool rect_overlaps(struct rect a, struct rect b);
bool rect_contains(struct rect outer, struct rect inner);
bool rect_has(struct rect r, int x, int y);

/* A picture that the graphics card keeps. All 0: there is none. (card.c) */
struct layer {
    uint32_t number;
    unsigned start;                 /* the card_start that it is from */
    int w, h;
};

/* ---- windows.c ------------------------------------------------------------------- */

#define EVENT_QUEUE 64

/* Where a window is: where the user put it, or a part of the screen that it
   fills. */
enum zone { ZONE_FREE, ZONE_FULL, ZONE_LEFT, ZONE_RIGHT, ZONE_TOP_LEFT, ZONE_TOP_RIGHT, ZONE_BOTTOM_LEFT,
            ZONE_BOTTOM_RIGHT };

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
    char icon[ICON_NAME];
    int workspace;
    int shown;                      /* of 255: less while it fades in (animate.c) */
    int version;                    /* of the protocol its program speaks */
    bool swept;                     /* Win+D minimised it */
    bool aside;                     /* only while bench draws: it was not minimised before */
    enum zone zone;
    struct rect free;               /* its frame before it went to that zone */
    /* A new size takes effect when the program has drawn it. Until then: */
    bool asked;                     /* it has not answered yet */
    bool placed;                    /* still where we put it when it opened */
    bool has_goal;                  /* where the frame goes: */
    struct rect goal;
    bool goal_right, goal_bottom;   /* these edges stay, if it takes another size */
    bool wants_frame;               /* send EVENT_FRAME after the next one */
    int drop_fd, drop_length;       /* what EVENT_DROP, still waiting, brings; -1: none */
    struct layer picture;         /* the whole window with its shadow, as the card has it, */
    int look;                       /* the frame_look that is on it, */
    bool frame_old;                 /* and what is not up to date: its title or icon, */
    struct rect content_old;        /* and a part of its drawing area (w 0: none) */
    struct window *owner;           /* a dialog: the window it belongs to, just below it */
    struct window *next;            /* the window just above this one */
};

extern struct window *bottom;       /* the pile, bottom window first */
extern struct window *focus;        /* the top one that is not hidden: it has the keys. NULL: none,
                                       or a click on the wallpaper took them */
extern int workspace;               /* the one that shows, from 0 */

bool hidden(const struct window *w);            /* minimised, or on another workspace */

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
void focus_desktop(bool yes);       /* no window has the keys, until one is raised or opened */
void set_minimised(struct window *w, bool minimised);
void set_title(struct window *w, const char *title);
void show_window(struct window *w);             /* wherever it is, and to the front */
void set_workspace(int number);
void move_to_workspace(struct window *w, int number);
void move_window(struct window *w, int x, int y);
void replace_pixels(struct window *w, uint32_t *pixels, int width, int height);
/* Ask its program for a new size. False if it cannot be resized. */
bool request_resize(struct window *w, int width, int height);
/* The same for its whole frame, and where that goes once it is that big. */
bool request_frame(struct window *w, struct rect frame, bool keep_right, bool keep_bottom);
struct rect zone_rect(enum zone zone);
bool place_window(struct window *w, enum zone zone);
void work_area_changed(void);                   /* the dock came, went or grew */

/* ---- frames.c -------------------------------------------------------------------- */

/* A window's parts. Every window has the same: a title bar with its boxes,
   and a border whose edges resize it if the program lets them. A dialog has
   only the close box, and the login window none at all. */
enum part { PART_NONE, PART_CONTENT, PART_TITLE, PART_CLOSE, PART_MAXIMISE, PART_MINIMISE, PART_EDGE };
enum { EDGE_LEFT = 1, EDGE_RIGHT = 2, EDGE_TOP = 4, EDGE_BOTTOM = 8 };

struct rect frame_rect(const struct window *w);
struct rect content_rect(const struct window *w);
struct rect grip_rect(const struct window *w);
/* What is at (x, y), and whose. PART_EDGE: which ones, in `edges`. */
enum part part_at(int x, int y, struct window **w, int *edges);
/* The box under the pointer looks different, and so does one held down.
   NULL: none is. */
void light_box(const struct window *w, enum part box, bool held);
void damage_frame(struct window *w);            /* its title bar and borders only: they changed */
/* A number that is another one when the frame has to look different, but for the title and icon. */
int frame_look(const struct window *w);
void draw_frame(struct canvas *on, const struct window *w, int ox, int oy);
/* Some of the frame lies over the drawing area: is any of that in r? */
bool over_content(const struct window *w, struct rect r);
void draw_over_content(struct canvas *on, const struct window *w, int ox, int oy);

/* ---- clients.c ------------------------------------------------------------------- */

#define MAX_CLIENTS 27              /* channels. Each takes one of our 64 descriptors, and what they
                                       copy, drag and drop takes more: always leave room */
#define MAX_WINDOWS (MAX_CLIENTS - PANELS - 2)      /* so that there is always room for the panels, and
                                                       for the windows command to close some */

bool clients_start(int channel);    /* where they connect: listening already */
/* Fill in what to wait for: how many entries. Then act on what came. */
bool clients_have_room(void);        /* for a new one; if not, look again soon: they wait */
int clients_poll(struct pollfd *fds);
void clients_handle(const struct pollfd *fds, int count);
void send_event(struct window *w, struct window_event e);
void send_close(struct window *w);
/* After a frame: tell the programs that asked. True if any wait for the next. */
void send_frames(int64_t now);
bool frames_wanted(void);

/* ---- clipboard.c ----------------------------------------------------------------- */

/* Our own copy of text that a program sent, for reading only; -1 if it may
   not be used. */
int copy_text(int fd, int bytes);
bool clipboard_put(int fd, int bytes, bool cut);        /* what a program sent; false: it may not be used */
int clipboard_get(int *bytes, int *cut);        /* the memory to send (ours), or -1: it is empty */

/* ---- compose.c ------------------------------------------------------------------- */

extern struct canvas screen;        /* the picture that display_present shows */
extern struct rect outline;         /* while an edge is dragged (w 0: none) */

bool compose_start(int display, const struct display_info *info);
void background_changed(void);      /* the wallpaper or the theme: make it again */
void add_damage(int x, int y, int w, int h);
void damage_rect(struct rect r);
void damage_window(const struct window *w);     /* with its shadow */
void damage_outline(void);
bool have_damage(void);
void compose_all(void);             /* draw every damaged part, and show it */
void compose_restart(void);         /* INPUT_SCREEN: the card draws now, or not any more */
int64_t compose_unseen(void);       /* the same without showing it: how many us that took */
int stats_line(int line, char *out, size_t size);   /* 0: there is no such line */

/* ---- card.c ---------------------------------------------------------------------- */

/* Does the graphics card draw? Ask it, and forget every picture. Then the commands below
   collect, and card_finish has them done. False: it does not (any more), so draw in `screen`. */
bool card_start(int display);
bool card_draws(void);
void card_stop(void);               /* the CPU draws, until the next card_start */
bool card_finish(void);

/* Make it a picture of this size. True: it is new, and clear. */
bool picture_size(struct layer *p, int w, int h);
void picture_free(struct layer *p);
/* Draw a part of it again, on an empty canvas with alpha, whose top left corner is at (x, y) in the
   picture. In more than one piece if it is large. */
typedef void paint_function(struct canvas *on, int x, int y, const void *what);
void picture_paint(struct layer *p, struct rect part, paint_function *paint, const void *what);
bool card_painting(void);           /* that is going on */
void paint_solid(struct canvas *on, int x, int y, const struct canvas *from);      /* its pixels have no alpha */

/* On the screen, but only inside r: */
void card_picture(const struct layer *p, int x, int y, struct rect r, int alpha);
void card_shadow(struct layer *p, struct rect of, struct rect r);    /* draw_shadow */
void card_fill(struct rect at, struct rect r, uint32_t colour);
void card_keep(struct rect at, struct rect r);              /* fade_begin, */
void card_back(struct rect at, struct rect r, int alpha);   /* and fade_end: 255 - shown */
void card_glass(struct rect at, int radius, int tint);      /* draw_glass, all of it */
void card_show(const struct display_rect *part);            /* when all is drawn */

/* ---- input.c ---------------------------------------------------------------------- */

void handle_input(const struct input_event *e);
void input_forget(const struct window *w);      /* it is going: let go of it */

void input_let_go(void);                        /* of whatever is being moved or resized */
void input_resized(struct window *w);           /* it has its new size */
/* Is the mouse button that went down in its drawing area still held? Then
   that press is no longer the window's. */
bool take_press(const struct window *w, int *x, int *y);

/* ---- shortcuts.c ------------------------------------------------------------------- */

bool shortcut_key(const struct input_event *e); /* true: it was for us */
void shortcut_mouse(int buttons);
void switcher_forget(const struct window *w);
void draw_switcher(struct canvas *on, int ox, int oy, struct rect r);
void card_switcher(struct rect r);

bool switcher_glass(struct rect *r);            /* where it is; false: it is closed */
void switcher_close(void);

/* ---- glass.c ------------------------------------------------------------------------ */

#define TINT       178              /* of 255: how little of what is behind it shows */
#define SHEEN      34               /* the reflection along the top */
#define TINT_LARGE 214              /* where there is much to read on it */

/* Glass over what is on the canvas now, all of it at once: see
   compose_around. Then the light along its edge. */
void draw_glass(struct canvas *on, struct rect r, int ox, int oy, int radius, int tint);
void draw_glass_edge(struct canvas *on, struct rect r, int ox, int oy, int radius);
struct rect with_shadow(struct rect r);
void draw_shadow(struct canvas *on, struct rect r, int ox, int oy);

/* ---- animate.c --------------------------------------------------------------------- */

void animate_setting(void);         /* read it (again) */
int fade_from(void);                /* what fades in starts with this `shown`: 0, or 255 if nothing moves */
void animate_open(struct window *w);
void animate_close(struct window *w);   /* call it while it still shows */
bool animating(void);
void animate(int64_t now);          /* before each frame */
struct window *ghost(int i);        /* what still shows of closed windows; NULL: no more */
/* Around drawing something that is only `shown` of 255 there. */
void fade_begin(const struct canvas *view, int shown);
void fade_end(struct canvas *view, int shown);

/* ---- wallpaper.c --------------------------------------------------------------------- */

void wallpaper_draw(struct canvas *on);
bool wallpaper_setting_changed(void);
bool wallpaper_is_old(void);        /* time for the next one */

/* ---- notices.c ----------------------------------------------------------------------- */

/* text: DISPLAY_TEXT_MAX bytes, as in DISPLAY_NOTIFY. app: the short name of an app
   that we do not trust, which has only a few at once; or NULL. */
void notice_add(pid_t from, const char *app, const char *text);
void show_notice(const char *format, ...) __attribute__((format(printf, 1, 2)));     /* one of ours */
bool notice_get(int number, struct display_message *out);       /* 0: the newest. False: no more */
bool notice_dismiss(int id, bool show);     /* 0: all. False: there is none */
bool notices_unseen(void);
void notices_seen(void);

/* ---- drag.c ------------------------------------------------------------------------ */

void drag_begin(struct window *w, const struct display_message *m, int fd);
bool drag_is_on(void);
void drag_mouse(int x, int y, bool held, int modifiers);
void drag_end(bool dropped, bool let_go);        /* let_go: not Esc, but the button */
int drag_step(void);                            /* the number of the newest EVENT_DRAG */
void drag_answer(const struct window *w, int step, bool yes);
void drag_forget(const struct window *w);       /* it is going */
void draw_drag(struct canvas *on, int ox, int oy, struct rect r);
void card_drag(struct rect r);

/* ---- panels.c ----------------------------------------------------------------------- */

/* A program wants to be the panel m->key. What it draws is in the window we
   give back, which is not one of the pile. NULL (errno) if it cannot be. */
struct window *panel_add(int channel, const struct display_message *m, uint32_t *pixels);
void panel_remove(struct window *w);
bool panel_pixels(struct window *w, uint32_t *pixels, int width, int height);  /* for the next update */
void panel_update(struct window *w, struct rect part);
int work_bottom(void);              /* windows that fill the screen end here, above the dock */
bool panel_shows(int which);
void show_panel(int which, bool show);          /* the launcher or one after it */
void place_menu(int x, int y);      /* where the pointer was: call it before show_panel */
void hide_popups(void);             /* the launcher, quick settings and the menu */
bool popup_key(int key);            /* false: none is open, and the key is for a window */
void icons_key(int key, int modifiers);         /* no window has the keys */
bool panel_fade(int which, int shown);  /* for bench: this much of it shows. False: it is not there */
bool panels_moving(void);           /* fading in or out: */
void panels_move(int step);
/* The panels' share of the mouse: true if no window may see it. `busy`: a
   window has the mouse. */
bool panel_mouse(int x, int y, int buttons, int wheel, int modifiers, bool busy);
/* For dragging: is the left button that went down on it still held? Then that
   press is no longer the panel's. */
bool panel_take_press(const struct window *w);
struct window *icons_at(int x, int y);          /* the icons' panel, if the wallpaper is there; or NULL */
bool is_panel(const struct window *w);
struct rect panel_rect(const struct window *w); /* where it is */
void icons_focus(bool yes);         /* the keys are theirs now, or not any more: EVENT_FOCUS */
bool has_clipboard(const struct window *w);     /* it may copy and paste: it has the keys */
void windows_changed(void);         /* or what else the panels show: they will be told */
void tell_panels(void);
void tell_theme(void);              /* them too: EVENT_THEME */
int panel_line(int line, char *out, size_t size);       /* 0: there is no such line */
int panel_glass(struct rect *out);  /* where glass is over the windows: how many, at most PANELS - 1 */
void draw_icons(struct canvas *on, int ox, int oy, struct rect r);
void draw_bar(struct canvas *on, int ox, int oy);
void draw_panels(struct canvas *on, int ox, int oy, struct rect r);
/* The same by the graphics card. */
void card_icons(struct rect r);
void card_bar(struct rect r);
void card_panels(struct rect r);

/* ---- shell.c ---------------------------------------------------------------------- */

void shell_start(bool after_crash);
void start_command(char *line);     /* "program arguments"; it is changed */
void start_terminal(void);
void shell_tick(void);              /* programs that ended */
bool part_runs(int which);          /* does the program of this panel run? */

/* ---- bench.c ---------------------------------------------------------------------- */

/* Measure, and `say` the result line by line. False if that could not be said. */
bool bench(bool (*say)(void *to, const char *line), void *to);

/* ---- main.c ------------------------------------------------------------------------ */

int64_t now_us(void);
bool quitting(void);
void desktop_quit(int code);        /* close every window, then end with this exit code */
int desktop_sleep(void);            /* the machine sleeps, and then all goes on */
void settings_reload(void);         /* the user changed them */
extern bool login_screen;           /* only the login window: no panels, no boxes */
