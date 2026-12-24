/* What programs and the display server (/bin/desktop) say to each other.
   Programs use the window calls in inos.h, which speak this for them
   (window.c); the server is in user/desktop.

   A program connects to DISPLAY_CHANNEL once for each window: the channel
   is the window, and closing it (or ending) closes the window. Every
   message, both ways, is one struct display_message.

   The window's pixels are shared memory that the program makes, seals
   against shrinking, and sends along: width * height of 0x00RRGGBB, row
   after row. They never pass through the server's channel.

   This is version 2 (1 had no DISPLAY_ICON and DISPLAY_FRAME), and programs that are already built speak it, so what
   is here never changes: not a number, not the place of a field, not the
   size of the message (user/apitest.c checks that). What is new gets a new
   number or one of the spare fields, and a new DISPLAY_VERSION. A program
   says its version when it opens a window; the server speaks every version
   up to its own, sends no program an event newer than that, and refuses a
   newer program (EOPNOTSUPP). */
#pragma once
#include <stdint.h>

#define DISPLAY_CHANNEL "/display"
#define DISPLAY_VERSION  2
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
                               the shared memory it carries (sealed too)     */
    DISPLAY_PASTE  = 5,     /* asks for EVENT_PASTE                          */
    DISPLAY_TITLE  = 6,     /* text: the window's new title                  */
    DISPLAY_DRAG   = 7,     /* while the mouse button is down in the window: kind,
                               and width bytes, in the shared memory it carries;
                               text: what the pointer shows                  */
    DISPLAY_ACCEPT = 8,     /* the answer to EVENT_DRAG: id, the one that had, and
                               key: 1 if it may be dropped there, or 0       */
    /* Since version 2 */
    DISPLAY_ICON   = 9,     /* text: its name in /icons                      */
    DISPLAY_FRAME  = 10,    /* asks for EVENT_FRAME                          */

    /* To a program */
    DISPLAY_OPENED = 50,    /* the answer to DISPLAY_OPEN: error, or the window's
                               id; and the server's version                  */
    DISPLAY_EVENT  = 51,    /* event, key, x, y, buttons, modifiers, wheel: see
                               user/gui.h. EVENT_PASTE and EVENT_DROP: width bytes
                               of text, in the memory it carries, or 0.
                               EVENT_DRAG: id, for the answer                */

    /* To manage any window (the windows command): root only. Each is
       answered with zero or more lines or windows, then DISPLAY_DONE. */
    DISPLAY_LIST       = 100,   /* gives a DISPLAY_WINDOW for each, bottom first  */
    DISPLAY_STATS      = 101,   /* gives a few DISPLAY_LINEs                      */
    DISPLAY_MINIMISE   = 102,   /* id */
    DISPLAY_RESTORE    = 103,   /* id */
    DISPLAY_RAISE      = 104,   /* id */
    DISPLAY_MOVE       = 105,   /* id, x, y */
    DISPLAY_ASK_RESIZE = 106,   /* id, width, height: asks the window's program   */

    DISPLAY_PLACE      = 107,   /* id, key: 0 its own size, 1 maximised, 2 the left half,
                                   3 the right half, 4 to 7 the quarters          */
    DISPLAY_WORKSPACE  = 108,   /* key: 0 to 3; id: this window goes there, or 0: show it */

    DISPLAY_WINDOW     = 150,   /* id, x, y, width, height, flags, text, key: workspace */
    DISPLAY_LINE       = 151,   /* text                                           */
    DISPLAY_DONE       = 152,   /* error                                          */
};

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
