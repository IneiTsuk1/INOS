/* The keys that are for the desktop and not for a program, and the window
   switcher (Alt+Tab). Keys are known by their USB usage numbers, which are
   the same on every keyboard layout. */
#include "desktop.h"

enum { KEY_1 = 0x1E, KEY_4 = 0x21, KEY_A = 0x04, KEY_D = 0x07, KEY_I = 0x0C, KEY_T = 0x17, KEY_ESC = 0x29,
       KEY_TAB = 0x2B, KEY_F4 = 0x3D, ARROW_RIGHT = 0x4F, ARROW_LEFT = 0x50, ARROW_DOWN = 0x51, ARROW_UP = 0x52,
       LEFT_WINDOWS = 0xE3, RIGHT_WINDOWS = 0xE7 };

/* ---- The window switcher ----------------------------------------------------------- */

#define ROW_H  42
#define LIST_W 380
#define PAD    8

static struct window *list[MAX_CLIENTS];    /* the one used last first */
static int count, at;               /* count 0: it is closed */
static bool list_old;               /* the graphics card has another one */

static struct rect list_rect(void) {
    int rows = (screen.height - TOP_BAR - 2 * PAD) / ROW_H, h = (count < rows ? count : rows) * ROW_H + 2 * PAD;
    return (struct rect){ (screen.width - LIST_W) / 2, (screen.height - h) / 2, LIST_W, h };
}

static void damage_list(void) {
    damage_rect(with_shadow(list_rect()));
    list_old = true;
}

static void open_switcher(void) {
    struct window *pile[MAX_CLIENTS];
    int n = 0;
    for (struct window *w = bottom; w && n < MAX_CLIENTS; w = w->next) {
        if (w->owner == NULL && w->workspace == workspace) pile[n++] = w;
    }
    for (int i = 0; i < n; i++) list[i] = pile[n - 1 - i];
    count = n;
    at = 0;
    if (n > 0) damage_list();
}

static void close_switcher(bool choose) {
    if (count == 0) return;
    damage_list();
    count = 0;
    if (choose) show_window(list[at]);
}

bool switcher_glass(struct rect *r) {
    *r = list_rect();
    return count > 0;
}

void switcher_close(void) {
    close_switcher(false);
}

void switcher_forget(const struct window *w) {
    for (int i = 0; i < count; i++) {
        if (list[i] != w) continue;
        damage_list();
        memmove(&list[i], &list[i + 1], (size_t)(count - i - 1) * sizeof(list[0]));
        count--;
        if (at > i || at == count) at--;
        if (at < 0) at = 0;
        return;
    }
}

static void draw_rows(struct canvas *on, struct rect l, int ox, int oy) {
    const struct theme *th = theme();
    int x = l.x - ox, y = l.y - oy, rows = (l.h - 2 * PAD) / ROW_H, first = at < rows ? 0 : at - rows + 1;
    draw_glass_edge(on, l, ox, oy, GLASS_RADIUS);
    for (int i = 0; i < rows && first + i < count; i++) {
        const struct window *w = list[first + i];
        int row = y + PAD + i * ROW_H;
        bool chosen = first + i == at;
        if (chosen) canvas_round(on, x + PAD, row, l.w - 2 * PAD, ROW_H, 8, th->accent, 255);
        icon_draw(on, x + PAD + 6, row + (ROW_H - 32) / 2, 32, w->icon);
        draw_text(on, x + PAD + 50, row, l.w - 2 * PAD - 60, ROW_H, w->title,
                  chosen ? th->accent_ink : w->minimised ? th->panel_dim : th->panel_ink);
    }
}

void draw_switcher(struct canvas *on, int ox, int oy, struct rect r) {
    struct rect l = list_rect();
    if (count == 0 || !rect_overlaps(with_shadow(l), r)) return;
    draw_shadow(on, l, ox, oy);
    if (!rect_overlaps(l, r)) return;           /* only its shadow is there */
    draw_glass(on, l, ox, oy, GLASS_RADIUS, TINT);
    draw_rows(on, l, ox, oy);
}

static void paint_rows(struct canvas *on, int x, int y, const void *what) {
    const struct rect *l = what;
    draw_rows(on, *l, l->x + x, l->y + y);
}

void card_switcher(struct rect r) {
    static struct layer shadow, rows;
    struct rect l = list_rect();
    if (count == 0 || !rect_overlaps(with_shadow(l), r)) return;
    card_shadow(&shadow, l, r);
    if (!rect_overlaps(l, r)) return;
    card_glass(l, GLASS_RADIUS, TINT);
    if (picture_size(&rows, l.w, l.h) || list_old) picture_paint(&rows, (struct rect){ 0, 0, l.w, l.h }, paint_rows, &l);
    list_old = false;
    card_picture(&rows, l.x, l.y, r, 255);
}

/* ---- Arranging windows ------------------------------------------------------------------- */

/* Where an arrow takes a window: from the whole screen to a half, from there
   to a quarter, and back. */
static enum zone next_zone(enum zone z, uint32_t arrow) {
    static const enum zone up[] = { ZONE_FULL, ZONE_FULL, ZONE_TOP_LEFT, ZONE_TOP_RIGHT, ZONE_FULL, ZONE_FULL,
                                    ZONE_LEFT, ZONE_RIGHT };
    static const enum zone down[] = { ZONE_FREE, ZONE_FREE, ZONE_BOTTOM_LEFT, ZONE_BOTTOM_RIGHT, ZONE_LEFT,
                                      ZONE_RIGHT, ZONE_BOTTOM_LEFT, ZONE_BOTTOM_RIGHT };
    static const enum zone left[] = { ZONE_LEFT, ZONE_LEFT, ZONE_LEFT, ZONE_FREE, ZONE_TOP_LEFT, ZONE_TOP_LEFT,
                                      ZONE_BOTTOM_LEFT, ZONE_BOTTOM_LEFT };
    static const enum zone right[] = { ZONE_RIGHT, ZONE_RIGHT, ZONE_FREE, ZONE_RIGHT, ZONE_TOP_RIGHT, ZONE_TOP_RIGHT,
                                       ZONE_BOTTOM_RIGHT, ZONE_BOTTOM_RIGHT };
    return (arrow == ARROW_UP ? up : arrow == ARROW_DOWN ? down : arrow == ARROW_LEFT ? left : right)[z];
}

static void arrange(uint32_t arrow) {
    struct window *w = window_root(focus);
    if (w == NULL) return;
    enum zone to = next_zone(w->zone, arrow);
    if (arrow == ARROW_DOWN && to == w->zone) set_minimised(w, true);
    else if (arrow == ARROW_DOWN && !w->resizable) set_minimised(w, true);
    else if (dialog_of(w) == NULL) place_window(w, to);     /* it cannot draw while it waits */
}

/* Win+D: minimise every window, and the next time bring those back. */
static void show_desktop(void) {
    bool any = false;
    for (struct window *w = bottom; w; w = w->next) any |= !hidden(w);
    for (struct window *w = bottom; w; w = w->next) {
        if (w->owner || w->workspace != workspace) continue;
        if (any) {
            w->swept = !w->minimised;
            set_minimised(w, true);
        } else if (w->swept) {
            set_minimised(w, false);
        }
    }
}

/* ---- Keys ------------------------------------------------------------------------------------ */

static bool windows_alone;          /* the Windows key is down, and nothing else happened since */

void shortcut_mouse(int buttons) {
    if (buttons == 0) return;
    windows_alone = false;
    close_switcher(false);
}

static bool windows_key(uint32_t code, bool shift, bool quick) {
    if (code >= ARROW_RIGHT && code <= ARROW_UP) {
        arrange(code);
    } else if (code >= KEY_1 && code < KEY_1 + WORKSPACES) {
        if (!shift) set_workspace((int)(code - KEY_1));
        else if (focus) move_to_workspace(focus, (int)(code - KEY_1));
    } else if (code == KEY_D) {
        show_desktop();
    } else if (code == KEY_A) {
        show_panel(PANEL_QUICK, !quick);
    } else if (code == KEY_I) {
        char settings[] = "settings";
        start_command(settings);
    }
    return true;                                /* the others mean nothing yet: no program gets them */
}

bool shortcut_key(const struct input_event *e) {
    bool down = e->state != INPUT_RELEASED;
    int held = (int)e->modifiers & (INPUT_SHIFT | INPUT_CTRL | INPUT_ALT | INPUT_WINDOWS);
    if (e->code == LEFT_WINDOWS || e->code == RIGHT_WINDOWS) {
        /* On its own it opens the menu, when it is let go. */
        if (e->state == INPUT_PRESSED) windows_alone = true;
        if (!down && windows_alone) show_panel(PANEL_LAUNCHER, !panel_shows(PANEL_LAUNCHER));
        if (!down) windows_alone = false;
        return true;
    }
    if (down) windows_alone = false;
    if (count > 0) {
        if (!(held & INPUT_ALT)) {              /* Alt was let go: that one */
            close_switcher(true);
        } else if (down && e->code == KEY_TAB) {
            at = (at + (held & INPUT_SHIFT ? count - 1 : 1)) % count;
            damage_list();
        } else if (down && e->code == KEY_ESC) {
            close_switcher(false);
        }
        return true;
    }
    if (!down) return false;
    if (held & INPUT_WINDOWS) {
        bool quick = panel_shows(PANEL_QUICK);
        hide_popups();
        return windows_key(e->code, held & INPUT_SHIFT, quick);
    }
    if ((held & ~INPUT_SHIFT) == INPUT_ALT && e->code == KEY_TAB) {
        hide_popups();
        open_switcher();
        if (count > 0) at = held & INPUT_SHIFT ? count - 1 : count > 1;
        /* If the top one is minimised too, the first is the one to go to. */
        if (count > 0 && !(held & INPUT_SHIFT) && focus == NULL) at = 0;
        return true;
    }
    if (held == INPUT_ALT && e->code == KEY_F4) {
        if (focus) send_close(focus);
        return true;
    }
    if (held == (INPUT_CTRL | INPUT_ALT)) {
        if (e->code == KEY_T) {
            if (e->state == INPUT_PRESSED) start_terminal();
            return true;
        }
        if (e->code == ARROW_LEFT || e->code == ARROW_RIGHT) {
            set_workspace((workspace + (e->code == ARROW_LEFT ? WORKSPACES - 1 : 1)) % WORKSPACES);
            return true;
        }
    }
    return false;
}
