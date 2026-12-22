/* What programs and the display server (/bin/desktop) say to each other.
   Programs use the window calls in inos.h, which speak this for them
   (window.c); the server is in user/desktop.

   A program connects to DISPLAY_CHANNEL once for each window: the channel
   is the window, and closing it (or ending) closes the window. Every
   message, both ways, is one struct display_message.

   The window's pixels are shared memory that the program makes, seals
   against shrinking, and sends along: width * height of 0x00RRGGBB, row
   after row. They never pass through the server's channel. */
#pragma once
#include <stdint.h>

#define DISPLAY_CHANNEL "/display"
#define DISPLAY_TEXT_MAX 120
#define DISPLAY_MAX_SIDE 4096           /* a window's largest width or height */
#define CLIPBOARD_MAX    (1 << 20)      /* bytes */

enum display_message_type {
    /* From a program */
    DISPLAY_OPEN = 1,       /* width, height, flags, x, y (x -1: the server chooses),
                               text: the title. Carries the pixels. With
                               WINDOW_DIALOG, id: the window it belongs to   */
    DISPLAY_UPDATE,         /* x, y, width, height: this part changed         */
    DISPLAY_RESIZE,         /* width, height: here are pixels of a new size   */
    DISPLAY_COPY,           /* width: that many bytes of text for the clipboard, in
                               the shared memory it carries (sealed too)     */
    DISPLAY_PASTE,          /* asks for EVENT_PASTE                          */

    /* To a program */
    DISPLAY_OPENED,         /* the answer to DISPLAY_OPEN: error, or the window's id */
    DISPLAY_EVENT,          /* event, key, x, y, buttons, modifiers, wheel: see
                               user/gui.h. EVENT_PASTE: width bytes of text, in the
                               memory it carries, or 0                       */

    /* To manage any window (the windows command): root only. Each is
       answered with zero or more lines or windows, then DISPLAY_DONE. */
    DISPLAY_LIST = 100,     /* gives a DISPLAY_WINDOW for each, bottom first  */
    DISPLAY_STATS,          /* gives a few DISPLAY_LINEs                      */
    DISPLAY_MINIMISE,       /* id */
    DISPLAY_RESTORE,        /* id */
    DISPLAY_RAISE,          /* id */
    DISPLAY_MOVE,           /* id, x, y */
    DISPLAY_ASK_RESIZE,     /* id, width, height: asks the window's program   */

    DISPLAY_WINDOW,         /* id, x, y, width, height, flags, text           */
    DISPLAY_LINE,           /* text                                           */
    DISPLAY_DONE,           /* error                                          */
};

/* flags, besides those of inos.h: WINDOW_RESIZABLE (1), WINDOW_BEHIND (2),
   WINDOW_DIALOG (4) */
#define DISPLAY_MINIMISED 0x100
#define DISPLAY_FOCUSED   0x200

struct display_message {
    int32_t type;
    int32_t error;                  /* an errno value, or 0 */
    int32_t id;
    int32_t flags;
    int32_t x, y, width, height;
    int32_t event, key, buttons, modifiers, wheel;
    char text[DISPLAY_TEXT_MAX];    /* always ends with a '\0' */
};
