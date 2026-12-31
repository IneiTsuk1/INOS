/* What programs and the display server (/bin/desktop) say to each other.
   Programs use the window calls in inos.h, which speak this for them
   (window.c); the server is in user/desktop/desktop.

   A program connects to DISPLAY_CHANNEL once for each window: the channel
   is the window, and closing it (or ending) closes the window. Every
   message, both ways, is one struct display_message.

   The window's pixels are shared memory that the program makes, seals
   against shrinking, and sends along: width * height of 0x00RRGGBB, row
   after row. They never pass through the server's channel.

   This is version 5 (1 had no DISPLAY_ICON and DISPLAY_FRAME, 2 no
   DISPLAY_NOTIFY and EVENT_THEME, 3 no DISPLAY_SETTING, 4 no
   DRAG_TAB and KEY_F2), and programs that are already built
   speak it, so what is here never changes: not a number, not the place of a field, not the
   size of the message (user/tests/apitest.c checks that). What is new gets a new
   number or one of the spare fields, and a new DISPLAY_VERSION. A program
   says its version when it opens a window; the server speaks every version
   up to its own, sends no program an event newer than that, and refuses a
   newer program (EOPNOTSUPP). */
#pragma once
#include <stdint.h>

#define DISPLAY_CHANNEL "/display"
#define DISPLAY_VERSION  5
#define DISPLAY_TEXT_MAX 120
#define DISPLAY_MAX_SIDE 4096           /* a window's largest width or height */
#define CLIPBOARD_MAX    (1 << 20)      /* bytes; and in a drag */

enum display_message_type {
    /* From a program */
    DISPLAY_OPEN   = 1,     /* version, width, height, flags, x, y (x -1: the server
                               chooses), text: the title. Carries the pixels. With
                               WINDOW_DIALOG, id: the window it belongs to   */
    DISPLAY_UPDATE = 2,     /* x, y, width, height: this part changed         */
    DISPLAY_RESIZE = 3,     /* width, height: here are pixels of a new size   */
    DISPLAY_COPY   = 4,     /* width: that many bytes of text for the clipboard, in
                               the shared memory it carries (sealed too).
                               key 1: files that were cut                    */
    DISPLAY_PASTE  = 5,     /* asks for EVENT_PASTE, which has that key      */
    DISPLAY_TITLE  = 6,     /* text: the window's new title                  */
    DISPLAY_DRAG   = 7,     /* while the mouse button is down in the window: kind,
                               and width bytes, in the shared memory it carries;
                               text: what the pointer shows                  */
    DISPLAY_ACCEPT = 8,     /* the answer to EVENT_DRAG: id, the one that had, and
                               key: 1 if it may be dropped there, or 0       */
    /* Since version 2 */
    DISPLAY_ICON   = 9,     /* text: its name in /icons                      */
    DISPLAY_FRAME  = 10,    /* asks for EVENT_FRAME                          */
    /* Since version 3 */
    DISPLAY_NOTIFY = 11,    /* a notification, from a program of the user's or root's,
                               with or without a window. text: its title, from
                               NOTICE_TEXT_AT on what it says, and from NOTICE_ICON_AT
                               on its icon's name. An app that does without some
                               permission gets its own title and icon        */
    /* Since version 4 */
    DISPLAY_SETTING = 12,   /* from an app of the user's, with or without a window: one
                               of its own settings (settings.h). text: the name; key:
                               SETTING_GET, SETTING_SET (from SETTING_VALUE_AT on its
                               value) or SETTING_REMOVE. The answer is a
                               DISPLAY_ANSWER, before anything else is read  */

    /* To a program */
    DISPLAY_OPENED = 50,    /* the answer to DISPLAY_OPEN: error, or the window's
                               id; and the server's version                  */
    DISPLAY_EVENT  = 51,    /* event, key, x, y, buttons, modifiers, wheel: see
                               user/lib/ui/gui.h. EVENT_PASTE and EVENT_DROP: width bytes
                               of text, in the memory it carries, or 0.
                               EVENT_DRAG: id, for the answer                */
    DISPLAY_ANSWER = 52,    /* to DISPLAY_SETTING: error, and the text again, with the
                               value for SETTING_GET (ENOENT: it has none)   */

    /* To manage any window (the windows command): only for root and the user whose
       desktop it is, without anything denied (EPERM). Each is
       answered with zero or more lines or windows, then DISPLAY_DONE. */
    DISPLAY_LIST       = 100,   /* gives a DISPLAY_WINDOW for each, bottom first  */
    DISPLAY_STATS      = 101,   /* gives a few DISPLAY_LINEs. key 1: measures first, some seconds */
    DISPLAY_MINIMISE   = 102,   /* id */
    DISPLAY_RESTORE    = 103,   /* id */
    DISPLAY_RAISE      = 104,   /* id */
    DISPLAY_MOVE       = 105,   /* id, x, y */
    DISPLAY_ASK_RESIZE = 106,   /* id, width, height: asks the window's program   */

    DISPLAY_PLACE      = 107,   /* id, key: 0 its own size, 1 maximised, 2 the left half,
                                   3 the right half, 4 to 7 the quarters          */
    DISPLAY_WORKSPACE  = 108,   /* key: 0 to 3; id: this window goes there, or 0: show it */

    /* For the desktop's own panels (panel.h) */
    DISPLAY_PANEL      = 110,   /* one of the panels: key, which; width, height; y:
                                   so many rows at the top have no glass under them.
                                   Carries the pixels, with alpha in the top byte: they
                                   show from the next DISPLAY_UPDATE. So do those of
                                   DISPLAY_RESIZE. The answer is a DISPLAY_OPENED    */
    DISPLAY_SCREEN     = 111,   /* DISPLAY_DONE has its width and height; x, y: where the
                                   part between the bar and the dock begins and ends */
    DISPLAY_SHOW       = 112,   /* id: PANEL_LAUNCHER, or one after it; key: 0 hide it, 1 show
                                   it, 2 the other one. PANEL_MENU: at x, y        */
    DISPLAY_START      = 113,   /* text: a program and its arguments              */
    DISPLAY_NOTICES    = 114,   /* gives a DISPLAY_LINE for each notification, newest
                                   first: id; x: how many seconds ago; text as in
                                   DISPLAY_NOTIFY                                 */
    DISPLAY_SESSION    = 115,   /* key: how to end, or sleep, from session.h      */
    DISPLAY_PANELS     = 116,   /* gives a DISPLAY_LINE for each, for tests       */
    DISPLAY_DISMISS    = 117,   /* id: forget this notification, or 0: all; key 1: and
                                   show the window of who sent it                 */
    DISPLAY_SETTINGS   = 118,   /* the user's settings changed (settings.h)       */

    DISPLAY_WINDOW     = 150,   /* id, x, y, width, height, flags, key: workspace, kind:
                                   the window it is a dialog of, or 0, text: the title,
                                   and from DISPLAY_ICON_AT on its icon           */
    DISPLAY_LINE       = 151,   /* text                                           */
    DISPLAY_DONE       = 152,   /* error. After DISPLAY_LIST also key: the workspace that
                                   shows, and flags: LIST_LAUNCHER ...            */
};

#define DISPLAY_ICON_AT 64              /* a title is shorter */
#define NOTICE_TEXT_AT  32
#define NOTICE_ICON_AT  104
#define SETTING_VALUE_AT 32             /* a name is shorter */
enum { SETTING_GET, SETTING_SET, SETTING_REMOVE };

/* After DISPLAY_LIST: what shows, or waits */
#define LIST_LAUNCHER 1
#define LIST_QUICK    2
#define LIST_NEWS     4                 /* a notification that quick settings have not shown yet */

/* Panels, and the events that only they get */
/* From the bottom up: the windows are between the bar and the dock. PANEL_ICONS
   gets the mouse on all of the wallpaper, not only on its picture, and the
   keys after a click there. */
enum { PANEL_ICONS, PANEL_BAR, PANEL_DOCK, PANEL_LAUNCHER, PANEL_QUICK, PANEL_TOAST, PANEL_MENU, PANELS };
#define PANEL_CHANGED 100               /* a window, the workspace, a notification, a panel or the
                                           room between the bar and the dock:
                                           ask for the list again                 */
#define PANEL_LEAVE   101               /* the pointer is no longer over it       */

/* flags, besides those of inos.h: WINDOW_RESIZABLE (1), WINDOW_BEHIND (2),
   WINDOW_DIALOG (4) */
#define DISPLAY_MINIMISED 0x100
#define DISPLAY_FOCUSED   0x200
#define DISPLAY_MAXIMISED 0x400

struct display_message {
    int32_t type;
    int32_t error;                  /* an errno value, or 0 */
    int32_t id;
    int32_t flags;
    int32_t x, y, width, height;
    int32_t event, key, buttons, modifiers, wheel;
    int32_t version;                /* DISPLAY_OPEN and DISPLAY_OPENED */
    int32_t kind;                   /* of what is dragged: DRAG_TEXT, DRAG_FILES */
    int32_t spare[3];               /* 0 */
    char text[DISPLAY_TEXT_MAX];    /* always ends with a '\0' */
};

/* For the library (window.c): send this on a channel of its own, and wait for the
   one message that answers it, which *m becomes. 0, or -1: ECONNREFUSED without a
   desktop, or the error in the answer. */
int desktop_ask(struct display_message *m);
