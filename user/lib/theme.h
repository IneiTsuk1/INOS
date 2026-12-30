/* The desktop's colours and text size: the toolkit, the window frames, the
   bar, the dock, the launcher and the login screen all draw with these.

   They come from /etc/theme, and then from .theme in the user's home
   directory, when a program first asks, and again before EVENT_THEME. One
   setting a line:

       base = dark            start from the light or the dark colours
       accent = #16a34a       any name below
       text_size = 14         pixels, 10 to 15
*/
#pragma once
#include <stdint.h>

#define THEME_COLOURS(X) \
    X(face)             /* a window's background                          */ \
    X(ink)              /* text on it                                     */ \
    X(dim)              /* less important text                            */ \
    X(edge)             /* the outlines of buttons and boxes              */ \
    X(accent)           /* what has the keys, and what is chosen          */ \
    X(accent_ink)       /* text on that                                   */ \
    X(button)                                                                \
    X(pressed)          /* a button held down, a line chosen but idle     */ \
    X(card)             /* a part of the window for one thing (UI_CARD)   */ \
    X(field)            /* where one types, and lists                     */ \
    X(title)            /* the frame of the window with the keys          */ \
    X(title_ink)        /* its title                                      */ \
    X(frame)            /* the frame of any other window                  */ \
    X(frame_ink)                                                             \
    X(close)            /* the close box                                  */ \
    X(box)              /* the other boxes, with the pointer on them      */ \
    X(panel)            /* glass is tinted with this; small dark windows  */ \
    X(panel_ink)                                                             \
    X(panel_dim)                                                             \
    X(panel_edge)       /* the light along the edge of glass              */ \
    X(panel_low)        /* a dark window's lower parts                    */ \
    X(alert)            /* what went wrong, on the bar                    */

struct theme {
#define X(name) uint32_t name;
    THEME_COLOURS(X)
#undef X
    int text_size;                  /* for font.h */
};

const struct theme *theme(void);
void theme_reload(void);            /* window_event does this */
