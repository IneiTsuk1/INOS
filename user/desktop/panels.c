/* The bar, the dock and the launcher. Each is a program (user/topbar.c,
   dock.c, launcher.c) that draws what is on it, with alpha; we put the glass
   under it, and decide where it is and when it gets the mouse and the keys.
   They are not in the pile of windows: the bar is below all of them, the
   other two above. Without them the desktop still works, with the keys. */
#include "desktop.h"

#define DOCK_GAP  8                 /* around the dock's glass */

struct panel {
    struct window w;                /* its content, and its events */
    bool there, visible;
    int clear, next_clear;          /* rows at the top without glass, which the mouse goes
                                       through: now, and from the first update on */
    struct canvas next;             /* what DISPLAY_UPDATE will show; no pixels: nothing new */
};
static struct panel panels[PANELS];
static struct panel *held;          /* a button went down on it: it gets the mouse until it is let go */
static struct panel *over;          /* the pointer was on it */
static bool changed;                /* tell them */

static struct panel *panel_of(const struct window *w) {
    for (int i = 0; i < PANELS; i++) if (panels[i].there && w == &panels[i].w) return &panels[i];
    return NULL;
}

/* All of it, also the rows without glass. */
static struct rect rect_of(const struct panel *p) {
    int w = p->w.content.width, h = p->w.content.height;
    struct rect r = { (screen.width - w) / 2, 0, w, h };
    if (p == &panels[PANEL_DOCK]) r.y = screen.height - DOCK_GAP - h;
    if (p == &panels[PANEL_LAUNCHER]) r.y = TOP_BAR + (work_bottom() - TOP_BAR - h) / 2;
    return r;
}

static struct rect glass_of(const struct panel *p) {
    struct rect r = rect_of(p);
    return (struct rect){ r.x, r.y + p->clear, r.w, r.h - p->clear };
}

static void damage_panel(const struct panel *p) {
    if (!p->visible) return;
    if (p == &panels[PANEL_BAR]) damage_rect(rect_of(p));
    else damage_rect(rect_union(rect_of(p), with_shadow(glass_of(p))));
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
    unmap(&p->next);
    unmap(&p->w.content);
    *p = (struct panel){ 0 };
    if (work_bottom() != bottom_was) work_area_changed();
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
        p->next.pixels = NULL;
        if (p != &panels[PANEL_LAUNCHER]) p->visible = true;
        damage_panel(p);
        if (work_bottom() != bottom_was) work_area_changed();
        return;
    }
    struct rect r = rect_of(p), all = { 0, 0, r.w, r.h };
    if (part.x < 0 || part.y < 0 || part.w > r.w - part.x || part.h > r.h - part.y) part = all;
    if (p->visible) add_damage(r.x + part.x, r.y + part.y, part.w, part.h);
}

/* ---- The launcher ------------------------------------------------------------------- */

bool launcher_shows(void) {
    return panels[PANEL_LAUNCHER].visible;
}

void show_launcher(bool show) {
    struct panel *p = &panels[PANEL_LAUNCHER];
    if (p->visible == show) return;
    if (p->w.content.pixels == NULL) {
        show_notice("The launcher is not running");
        return;
    }
    if (show) switcher_close();
    damage_panel(p);
    p->visible = show;
    damage_panel(p);
    if (!show && held == p) held = NULL;
    send_event(&p->w, (struct window_event){ .type = EVENT_FOCUS, .key = show });
    changed = true;
}

bool launcher_key(int key) {
    struct panel *p = &panels[PANEL_LAUNCHER];
    if (p->visible) send_event(&p->w, (struct window_event){ .type = EVENT_KEY, .key = key });
    return p->visible;
}

/* ---- The mouse ------------------------------------------------------------------------ */

static struct panel *panel_at(int x, int y) {
    for (int i = PANELS - 1; i >= 0; i--) {
        struct panel *p = &panels[i];
        if (!p->visible || !rect_has(glass_of(p), x, y)) continue;
        return i == PANEL_BAR && window_at(x, y) ? NULL : p;
    }
    return NULL;
}

bool panel_mouse(int x, int y, int buttons, int wheel, bool pressed, bool busy) {
    struct panel *p = held ? held : busy ? NULL : panel_at(x, y);
    if (over && over != p) send_event(&over->w, (struct window_event){ .type = PANEL_LEAVE });
    over = p;
    /* A click on a window or the wallpaper closes the launcher, and does what
       it always does. The bar and the dock have a button for it. */
    if (pressed && p == NULL) show_launcher(false);
    if (p == NULL) return false;
    if (pressed) held = p;
    if (buttons == 0) held = NULL;
    struct rect r = rect_of(p);
    struct window_event e = { .type = EVENT_MOUSE, .x = x - r.x, .y = y - r.y, .buttons = buttons };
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

int panel_line(int line, char *out, size_t size) {
    static const char *const names[PANELS] = { "bar", "dock", "launcher" };
    if (line >= PANELS) return 0;
    const struct panel *p = &panels[line];
    struct rect r = glass_of(p);
    if (!p->visible) return snprintf(out, size, "  %s: %s", names[line], p->there ? "hidden" : "not running");
    return snprintf(out, size, "  %s: at %d,%d, %d x %d pixels", names[line], r.x, r.y, r.w, r.h);
}

int panel_glass(struct rect *out) {
    int n = 0;
    for (int i = PANEL_DOCK; i < PANELS; i++) if (panels[i].visible) out[n++] = glass_of(&panels[i]);
    return n;
}

void draw_bar(struct canvas *on, int ox, int oy) {
    const struct panel *p = &panels[PANEL_BAR];
    if (p->visible) canvas_layer(on, -ox, -oy, &p->w.content);
}

void draw_panels(struct canvas *on, int ox, int oy, struct rect r) {
    for (int i = PANEL_DOCK; i < PANELS; i++) {
        const struct panel *p = &panels[i];
        if (!p->visible) continue;
        struct rect all = rect_of(p), glass = glass_of(p);
        if (rect_overlaps(with_shadow(glass), r)) draw_shadow(on, glass, ox, oy);
        if (rect_overlaps(glass, r)) {
            draw_glass(on, glass, ox, oy, PANEL_RADIUS, i == PANEL_LAUNCHER ? TINT_LARGE : TINT);
            draw_glass_edge(on, glass, ox, oy, PANEL_RADIUS);
        }
        if (rect_overlaps(all, r)) canvas_layer(on, all.x - ox, all.y - oy, &p->w.content);
    }
}
