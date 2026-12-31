/* The icons on the wallpaper, the bar, the dock, the launcher, quick settings,
   the notification that pops up, and the icons' menu (which has no glass: it looks as
   those in the windows). Each is of a program
   (user/desktop/icons.c, topbar.c, dock.c ...) that draws what is on it, with alpha; we
   put the glass under it, and decide where it is and when it gets the mouse and
   the keys. They are not in the pile of windows: the icons and the bar are below
   all of them, the others above. Without them the desktop still works, with the
   keys. */
#include "desktop.h"

#define DOCK_GAP  8                 /* around the dock's glass, and the one at the top right */
#define LIFT      12                /* so far it moves while it fades in */

struct panel {
    struct window w;                /* its content, and its events */
    bool there, visible;
    int shown;                      /* of 255: on its way to 255, or 0 if it is not visible */
    bool open;                      /* its program was told that it shows */
    int clear, next_clear;          /* rows at the top without glass, which the mouse goes
                                       through: now, and from the first update on */
    struct layer face, shadow;    /* as the graphics card has it: with the light along its edge, */
    struct rect face_old;           /* and which part of that is not up to date (w 0: none) */
    struct canvas next;             /* what DISPLAY_UPDATE will show; no pixels: nothing new */
};
static struct panel panels[PANELS];
static struct panel *held;          /* a button went down on it: it gets the mouse until it is let go */
static struct panel *over;          /* the pointer was on it */
static bool changed;                /* tell them */
static int menu_x, menu_y;
static int asked = -1;              /* this one shows once it is there: its program is still starting */

static struct panel *panel_of(const struct window *w) {
    for (int i = 0; i < PANELS; i++) if (panels[i].there && w == &panels[i].w) return &panels[i];
    return NULL;
}

/* All of it, also the rows without glass, when nothing moves. */
static struct rect place_of(const struct panel *p) {
    int w = p->w.content.width, h = p->w.content.height;
    struct rect r = { (screen.width - w) / 2, 0, w, h };
    if (p == &panels[PANEL_ICONS]) return (struct rect){ 0, TOP_BAR, w, h };
    if (p == &panels[PANEL_MENU]) {             /* beside the pointer, where there is room */
        r.x = menu_x + w <= screen.width ? menu_x : menu_x - w;
        r.y = menu_y + h <= work_bottom() ? menu_y : menu_y - h;
        if (r.x < 0) r.x = 0;
        if (r.y < TOP_BAR) r.y = TOP_BAR;
    }
    if (p == &panels[PANEL_DOCK]) r.y = screen.height - DOCK_GAP - h;
    if (p == &panels[PANEL_LAUNCHER]) r.y = TOP_BAR + (work_bottom() - TOP_BAR - h) / 2;
    if (p == &panels[PANEL_QUICK] || p == &panels[PANEL_TOAST]) {
        r.x = screen.width - DOCK_GAP - w;
        r.y = TOP_BAR + DOCK_GAP;
    }
    return r;
}

/* Where it is now. */
static struct rect rect_of(const struct panel *p) {
    struct rect r = place_of(p);
    int lift = LIFT * (255 - p->shown) / 255;
    r.y += p == &panels[PANEL_DOCK] ? lift : -lift;
    return r;
}

/* The icons, and their menu, are all their program's own. */
static bool has_glass(const struct panel *p) {
    return p != &panels[PANEL_ICONS] && p != &panels[PANEL_MENU];
}

static struct rect glass_of(const struct panel *p) {
    struct rect r = rect_of(p);
    return (struct rect){ r.x, r.y + p->clear, r.w, r.h - p->clear };
}

static void damage_panel(const struct panel *p) {
    if (p->shown == 0) return;
    if (p <= &panels[PANEL_BAR] || !has_glass(p)) damage_rect(rect_of(p));
    else damage_rect(rect_union(rect_of(p), with_shadow(glass_of(p))));
}

static void room_changed(void) {
    work_area_changed();
    changed = true;
}

int work_bottom(void) {
    const struct panel *dock = &panels[PANEL_DOCK];
    return dock->visible ? screen.height - 2 * DOCK_GAP - (dock->w.content.height - dock->clear) : screen.height;
}

/* ---- From their programs ----------------------------------------------------------- */

struct window *panel_add(int channel, const struct display_message *m, uint32_t *pixels) {
    if (login_screen || m->key < 0 || m->key >= PANELS || m->y < 0 || m->y >= m->height || m->width > screen.width ||
        m->height > screen.height || (m->key == PANEL_BAR && (m->width != screen.width || m->height != TOP_BAR))) {
        errno = EINVAL;
        return NULL;
    }
    struct panel *p = &panels[m->key];
    if (p->there) {
        errno = EBUSY;
        return NULL;
    }
    *p = (struct panel){ .there = true, .next_clear = m->y,
                         .next = { pixels, m->width, m->height, m->width } };
    p->w.channel = channel;
    p->w.drop_fd = -1;
    changed = true;
    if (m->key == PANEL_ICONS) icons_focus(focus == NULL);
    return &p->w;
}

static void unmap(struct canvas *c) {
    if (c->pixels) munmap(c->pixels, (size_t)c->width * (size_t)c->height * 4);
    c->pixels = NULL;
}

void panel_remove(struct window *w) {
    struct panel *p = panel_of(w);
    int bottom_was = work_bottom();
    damage_panel(p);
    if (held == p) held = NULL;
    if (over == p) over = NULL;
    drag_forget(w);
    if (w->drop_fd >= 0) close(w->drop_fd);
    picture_free(&p->face);
    picture_free(&p->shadow);
    unmap(&p->next);
    unmap(&p->w.content);
    *p = (struct panel){ 0 };
    if (work_bottom() != bottom_was) room_changed();
}

bool panel_pixels(struct window *w, uint32_t *pixels, int width, int height) {
    struct panel *p = panel_of(w);
    if (p == &panels[PANEL_BAR] || width > screen.width || height > screen.height || height <= p->next_clear) return false;
    unmap(&p->next);
    p->next = (struct canvas){ pixels, width, height, width };
    return true;
}

void panel_update(struct window *w, struct rect part) {
    struct panel *p = panel_of(w);
    if (p->next.pixels) {                       /* a new size: all of it, at once */
        int bottom_was = work_bottom();
        damage_panel(p);
        unmap(&p->w.content);
        p->w.content = p->next;
        p->clear = p->next_clear;
        p->face_old = (struct rect){ 0, 0, p->w.content.width, p->w.content.height };
        p->next.pixels = NULL;
        if (p < &panels[PANEL_LAUNCHER] && !p->visible) {
            p->visible = true;
            p->shown = p <= &panels[PANEL_BAR] ? 255 : fade_from();
        }
        damage_panel(p);
        if (work_bottom() != bottom_was) room_changed();
        if (asked == p - panels) {
            asked = -1;
            show_panel((int)(p - panels), true);
        }
        return;
    }
    struct rect r = rect_of(p), all = { 0, 0, r.w, r.h };
    if (part.x < 0 || part.y < 0 || part.w > r.w - part.x || part.h > r.h - part.y) part = all;
    p->face_old = p->face_old.w ? rect_union(p->face_old, part) : part;
    if (p->shown) add_damage(r.x + part.x, r.y + part.y, part.w, part.h);
}

/* ---- Showing and hiding them --------------------------------------------------------- */

static const char *const names[PANELS] = { "icons", "bar", "dock", "launcher", "quick", "toast", "menu" };

bool panel_shows(int which) {
    return panels[which].visible;
}

/* Tell its program, once it no longer shows: what it draws then is for the
   next time. */
static void tell_open(struct panel *p, bool open) {
    if (p->open == open) return;
    p->open = open;
    send_event(&p->w, (struct window_event){ .type = EVENT_FOCUS, .key = open });
}

void show_panel(int which, bool show) {
    struct panel *p = &panels[which];
    if (p->visible == show) return;
    if (p->w.content.pixels == NULL) {
        if (which == PANEL_TOAST) return;
        if (part_runs(which)) asked = which;
        else show_notice("/bin/%s is not running", names[which]);
        return;
    }
    if (show && which != PANEL_TOAST) {         /* one of them at a time has the keys */
        switcher_close();
        hide_popups();
    }
    if (which == PANEL_QUICK) notices_seen();
    if (show) tell_open(p, false);              /* it was still fading out */
    damage_panel(p);
    p->visible = show;
    if (fade_from()) p->shown = show ? 255 : 0;
    damage_panel(p);
    if (!show && held == p) held = NULL;
    if (show || p->shown == 0) tell_open(p, show);
    changed = true;
}

static const int popups[] = { PANEL_LAUNCHER, PANEL_QUICK, PANEL_MENU };
#define POPUPS ((int)(sizeof(popups) / sizeof(popups[0])))

void hide_popups(void) {
    asked = -1;
    for (int i = 0; i < POPUPS; i++) show_panel(popups[i], false);
}

void place_menu(int x, int y) {
    damage_panel(&panels[PANEL_MENU]);          /* the one before may be fading out */
    menu_x = x;
    menu_y = y;
    damage_panel(&panels[PANEL_MENU]);
}

bool popup_key(int key) {
    for (int i = 0; i < POPUPS; i++) {
        struct panel *p = &panels[popups[i]];
        if (!p->visible) continue;
        send_event(&p->w, (struct window_event){ .type = EVENT_KEY, .key = key });
        return true;
    }
    return false;
}

void icons_key(int key, int modifiers) {
    struct panel *p = &panels[PANEL_ICONS];
    if (p->there) send_event(&p->w, (struct window_event){ .type = EVENT_KEY, .key = key, .modifiers = modifiers });
}

void icons_focus(bool yes) {
    if (panels[PANEL_ICONS].there) tell_open(&panels[PANEL_ICONS], yes);
}

bool has_clipboard(const struct window *w) {
    return w == focus || (focus == NULL && w == &panels[PANEL_ICONS].w && panels[PANEL_ICONS].there);
}

bool panel_fade(int which, int shown) {
    struct panel *p = &panels[which];
    if (p->w.content.pixels == NULL) return false;
    damage_panel(p);
    p->shown = shown;                           /* panels_move goes on from there */
    damage_panel(p);
    return true;
}

bool panels_moving(void) {
    for (int i = 0; i < PANELS; i++) if (panels[i].shown != (panels[i].visible ? 255 : 0)) return true;
    return false;
}

void panels_move(int step) {
    for (int i = 0; i < PANELS; i++) {
        struct panel *p = &panels[i];
        int to = p->visible ? 255 : 0;
        if (p->shown == to) continue;
        damage_panel(p);
        if (abs(to - p->shown) <= step) p->shown = to;
        else p->shown += p->visible ? step : -step;
        damage_panel(p);
        if (p->shown == 0) tell_open(p, false);
    }
}

/* ---- The mouse ------------------------------------------------------------------------ */

/* A window's edge can be held from just outside it, where the wallpaper shows. */
static bool on_window(int x, int y) {
    struct window *w;
    int edges;
    return part_at(x, y, &w, &edges) != PART_NONE;
}

/* A menu is where its program drew it: beside that are only its shadow, and the room
   for another one. A click there is for what is under it. */
static bool on_menu(const struct panel *p, int x, int y) {
    struct rect r = rect_of(p);
    return p->w.content.pixels[(y - r.y) * p->w.content.pitch + x - r.x] >> 24 >= 128;
}

static struct panel *panel_at(int x, int y) {
    for (int i = PANELS - 1; i >= 0; i--) {
        struct panel *p = &panels[i];
        struct rect r = glass_of(p);
        if (i == PANEL_ICONS) r = (struct rect){ 0, TOP_BAR, screen.width, screen.height - TOP_BAR };
        if (!p->visible || !rect_has(r, x, y) || (i == PANEL_MENU && !on_menu(p, x, y))) continue;
        return (i == PANEL_BAR && window_at(x, y)) || (i == PANEL_ICONS && on_window(x, y)) ? NULL : p;
    }
    return NULL;
}

struct window *icons_at(int x, int y) {
    return panel_at(x, y) == &panels[PANEL_ICONS] ? &panels[PANEL_ICONS].w : NULL;
}

bool is_panel(const struct window *w) {
    return panel_of(w) != NULL;
}

struct rect panel_rect(const struct window *w) {
    return rect_of(panel_of(w));
}

bool panel_take_press(const struct window *w) {
    if (held == NULL || held != panel_of(w)) return false;
    held = NULL;
    return true;
}

bool panel_mouse(int x, int y, int buttons, int wheel, int modifiers, bool busy) {
    static int last;
    int went_down = buttons & ~last;
    bool pressed = went_down & MOUSE_LEFT;
    last = buttons;
    struct panel *p = held ? held : busy ? NULL : panel_at(x, y);
    if (over && over != p) send_event(&over->w, (struct window_event){ .type = PANEL_LEAVE });
    over = p;
    /* A click on a window or the wallpaper closes them, and does what it
       always does. The bar and the dock have buttons for them. */
    bool on_icons = p == &panels[PANEL_ICONS];
    if (went_down && (p == NULL || on_icons)) hide_popups();
    if (went_down && p != &panels[PANEL_MENU]) show_panel(PANEL_MENU, false);
    if (went_down && on_icons) focus_desktop(true);
    if (p == NULL) return false;
    if (pressed) held = p;
    if (buttons == 0) held = NULL;
    struct rect r = rect_of(p);
    struct window_event e = { .type = EVENT_MOUSE, .x = x - r.x, .y = y - r.y, .buttons = buttons,
                              .modifiers = modifiers };
    send_event(&p->w, e);
    if (wheel) {
        e.type = EVENT_WHEEL;
        e.wheel = wheel;
        send_event(&p->w, e);
    }
    return true;
}

/* ---- Telling them, and drawing them ---------------------------------------------------- */

void windows_changed(void) {
    changed = true;
}

void tell_panels(void) {
    if (!changed) return;
    changed = false;
    for (int i = 0; i < PANELS; i++) {
        if (panels[i].there) send_event(&panels[i].w, (struct window_event){ .type = PANEL_CHANGED });
    }
}

void tell_theme(void) {
    for (int i = 0; i < PANELS; i++) {
        if (panels[i].there) send_event(&panels[i].w, (struct window_event){ .type = EVENT_THEME });
    }
}

int panel_line(int line, char *out, size_t size) {
    if (line >= PANELS) return 0;
    const struct panel *p = &panels[line];
    struct rect r = place_of(p);
    if (!p->visible) return snprintf(out, size, "  %s: %s", names[line], p->there ? "hidden" : "not running");
    return snprintf(out, size, "  %s: at %d,%d, %d x %d pixels", names[line], r.x, r.y + p->clear, r.w,
                    r.h - p->clear);
}

int panel_glass(struct rect *out) {
    int n = 0;
    for (int i = PANEL_DOCK; i < PANELS; i++) if (panels[i].shown && has_glass(&panels[i])) out[n++] = glass_of(&panels[i]);
    return n;
}

void draw_icons(struct canvas *on, int ox, int oy, struct rect r) {
    const struct panel *p = &panels[PANEL_ICONS];
    struct rect at = rect_of(p);
    if (p->visible && rect_overlaps(at, r)) canvas_layer(on, at.x - ox, at.y - oy, &p->w.content);
}

void draw_bar(struct canvas *on, int ox, int oy) {
    const struct panel *p = &panels[PANEL_BAR];
    if (p->visible) canvas_layer(on, -ox, -oy, &p->w.content);
}

void draw_panels(struct canvas *on, int ox, int oy, struct rect r) {
    for (int i = PANEL_DOCK; i < PANELS; i++) {
        const struct panel *p = &panels[i];
        if (p->shown == 0 || !rect_overlaps(rect_union(rect_of(p), with_shadow(glass_of(p))), r)) continue;
        fade_begin(on, p->shown);
        struct rect all = rect_of(p), glass = glass_of(p);
        if (has_glass(p) && rect_overlaps(with_shadow(glass), r)) draw_shadow(on, glass, ox, oy);
        if (has_glass(p) && rect_overlaps(glass, r)) {
            draw_glass(on, glass, ox, oy, PANEL_RADIUS, i == PANEL_DOCK ? TINT : TINT_LARGE);
            draw_glass_edge(on, glass, ox, oy, PANEL_RADIUS);
        }
        if (rect_overlaps(all, r)) canvas_layer(on, all.x - ox, all.y - oy, &p->w.content);
        fade_end(on, p->shown);
    }
}

/* ---- The same by the graphics card -------------------------------------------------------- */

static void paint_face(struct canvas *on, int x, int y, const void *what) {
    const struct panel *p = what;
    struct rect glass = { 0, p->clear, p->w.content.width, p->w.content.height - p->clear };
    if (p > &panels[PANEL_BAR] && has_glass(p)) draw_glass_edge(on, glass, x, y, PANEL_RADIUS);
    canvas_layer(on, -x, -y, &p->w.content);
}

static void card_face(struct panel *p, struct rect r) {
    struct rect at = rect_of(p), all = { 0, 0, at.w, at.h };
    if (!rect_overlaps(at, r)) return;
    bool new = picture_size(&p->face, at.w, at.h);
    if (new || p->face_old.w) picture_paint(&p->face, new ? all : p->face_old, paint_face, p);
    p->face_old = (struct rect){ 0 };
    card_picture(&p->face, at.x, at.y, r, 255);
}

void card_icons(struct rect r) {
    if (panels[PANEL_ICONS].visible) card_face(&panels[PANEL_ICONS], r);
}

void card_bar(struct rect r) {
    if (panels[PANEL_BAR].visible) card_face(&panels[PANEL_BAR], r);
}

void card_panels(struct rect r) {
    for (int i = PANEL_DOCK; i < PANELS; i++) {
        struct panel *p = &panels[i];
        struct rect glass = glass_of(p), all = rect_union(rect_of(p), with_shadow(glass));
        if (p->shown == 0 || !rect_overlaps(all, r)) continue;
        if (p->shown < 255) card_keep(all, r);
        if (has_glass(p)) card_shadow(&p->shadow, glass, r);
        if (has_glass(p) && rect_overlaps(glass, r)) card_glass(glass, PANEL_RADIUS, i == PANEL_DOCK ? TINT : TINT_LARGE);
        card_face(p, r);
        if (p->shown < 255) card_back(all, r, 255 - p->shown);
    }
}
