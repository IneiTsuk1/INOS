#include "desktop.h"
#include "utf8.h"

struct window *bottom, *focus;
int workspace;
static int next_id = 1;

struct rect rect_union(struct rect a, struct rect b) {
    int x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
    int x1 = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w;
    int y1 = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
    return (struct rect){ x0, y0, x1 - x0, y1 - y0 };
}

bool rect_overlaps(struct rect a, struct rect b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

bool rect_contains(struct rect outer, struct rect inner) {
    return inner.x >= outer.x && inner.y >= outer.y &&
           inner.x + inner.w <= outer.x + outer.w && inner.y + inner.h <= outer.y + outer.h;
}

bool rect_has(struct rect r, int x, int y) {
    return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

/* ---- The pile --------------------------------------------------------------------- */

static struct window *top_window(void) {
    struct window *w = bottom;
    while (w && w->next) w = w->next;
    return w;
}

bool hidden(const struct window *w) {
    return w->minimised || w->workspace != workspace;
}

static bool on_desktop;             /* a click on the wallpaper took the keys from the windows */

/* The top window that is not hidden has the keys. When that changes,
   both frames change colour, and the programs are told. */
static void update_focus(void) {
    struct window *now = NULL;
    for (struct window *w = bottom; w; w = w->next) if (!hidden(w) && !on_desktop) now = w;
    icons_focus(now == NULL);
    if (now == focus) return;
    if (focus) {
        damage_frame(focus);
        send_event(focus, (struct window_event){ .type = EVENT_FOCUS, .key = 0 });
    }
    if (now) {
        damage_frame(now);
        send_event(now, (struct window_event){ .type = EVENT_FOCUS, .key = 1 });
    }
    focus = now;
    windows_changed();
}

void focus_desktop(bool yes) {
    if (yes == on_desktop) return;
    on_desktop = yes;
    update_focus();
}

struct window *window_with_id(int id) {
    for (struct window *w = bottom; w; w = w->next) if (w->id == id) return w;
    return NULL;
}

struct window *window_with_title(const char *title) {
    struct window *found = NULL;
    for (struct window *w = bottom; w; w = w->next) if (strcmp(w->title, title) == 0) found = w;
    return found;
}

struct window *window_at(int x, int y) {
    struct window *hit = NULL;
    for (struct window *w = bottom; w; w = w->next) {
        if (!hidden(w) && rect_has(frame_rect(w), x, y)) hit = w;
    }
    return hit;
}

struct window *dialog_of(const struct window *w) {
    for (struct window *d = bottom; d; d = d->next) if (d->owner == w) return d;
    return NULL;
}

struct window *window_root(struct window *w) {
    while (w && w->owner) w = w->owner;
    return w;
}

/* The window this new dialog belongs to, if it may: one of the same
   program, which has no other. */
static struct window *owner_for(int channel, const struct display_message *open) {
    struct channel_peer who, whose;
    struct window *owner = open->flags & WINDOW_DIALOG ? window_with_id(open->id) : NULL;
    if (owner == NULL || dialog_of(owner) || channel_peer(channel, &who) < 0 ||
        channel_peer(owner->channel, &whose) < 0 || who.pid != whose.pid) return NULL;
    return owner;
}

/* As many whole characters as fit. */
static void copy_title(struct window *w, const char *title) {
    size_t length = 0;
    for (size_t next; title[length] && (next = utf8_after(title, length)) < sizeof(w->title); ) length = next;
    memcpy(w->title, title, length);
    w->title[length] = '\0';
}

void set_title(struct window *w, const char *title) {
    copy_title(w, title);
    damage_frame(w);
    windows_changed();
}

struct window *window_add(int channel, const struct display_message *open, uint32_t *pixels) {
    struct window *w = calloc(1, sizeof(*w));
    if (w == NULL) return NULL;
    w->id = next_id++;
    w->channel = channel;
    w->drop_fd = -1;
    w->version = open->version;
    strcpy(w->icon, "program");
    copy_title(w, open->text);
    w->content = (struct canvas){ pixels, open->width, open->height, open->width };
    w->resizable = open->flags & WINDOW_RESIZABLE;
    w->owner = owner_for(channel, open);
    w->workspace = w->owner ? w->owner->workspace : workspace;
    int x = open->x, y = open->y;
    if (w->owner) {                             /* in the middle of it */
        struct rect o = frame_rect(w->owner), f = frame_rect(w);
        x = o.x + (o.w - f.w) / 2;
        y = o.y + (o.h - f.h) / 2;
        if (x < 0) x = 0;
    } else if (login_screen) {                         /* in the middle */
        x = (screen.width - open->width) / 2;
        y = (screen.height - open->height) / 2;
    } else if (x < 0) {
        /* Our choice: three places in a row, then the same three again a
           little lower and to the right, so no window hides another
           completely. */
        static int opened;
        int n = opened++, round = (n / 3) % 4;
        x = 40 + 340 * (n % 3) + 24 * round;
        y = 440 + 24 * round;
    }
    /* Keep it on the screen where it fits: a tall window placed low moves
       up, a wide one placed far right moves left. */
    struct rect f = frame_rect(w);
    if (y > work_bottom() - f.h) y = work_bottom() - f.h;
    if (x > screen.width - f.w) x = screen.width - f.w;
    w->x = x < 0 ? 0 : x;
    w->y = y < TOP_BAR ? TOP_BAR : y;
    w->placed = true;
    struct window *top = top_window();
    if (top && !(open->flags & WINDOW_BEHIND)) {
        top->next = w;                          /* a new window opens on top */
    } else {
        w->next = bottom;
        bottom = w;
    }
    animate_open(w);
    damage_window(w);
    windows_changed();
    if (w->owner && w->owner->minimised) w->minimised = true;
    else if (w->owner) raise_window(w);         /* the two together, on top */
    if (!(open->flags & WINDOW_BEHIND)) on_desktop = false;
    update_focus();
    return w;
}

static void unlink_window(struct window *w) {
    struct window **p = &bottom;
    while (*p != w) p = &(*p)->next;
    *p = w->next;
    w->next = NULL;
}

void window_remove(struct window *w) {
    struct window *dialog = dialog_of(w);
    if (dialog) {
        dialog->owner = NULL;                   /* it is on its own now, with every box */
        damage_frame(dialog);
    }
    input_forget(w);
    drag_forget(w);
    switcher_forget(w);
    unlink_window(w);
    animate_close(w);
    if (!hidden(w)) damage_window(w);
    windows_changed();
    if (focus == w) focus = NULL;
    update_focus();
    picture_free(&w->picture);
    munmap(w->content.pixels, (size_t)w->content.width * (size_t)w->content.height * 4);
    if (w->drop_fd >= 0) close(w->drop_fd);
    free(w);
}

static void put_on_top(struct window *w) {
    if (top_window() == w) return;
    unlink_window(w);
    struct window *top = top_window();
    if (top) top->next = w;
    else bottom = w;
    damage_window(w);                           /* it may have been partly hidden */
}

void raise_window(struct window *w) {
    focus_desktop(false);
    if (top_window() == w && w->owner == NULL) return;
    for (w = window_root(w); w; w = dialog_of(w)) put_on_top(w);
    update_focus();
}

void set_minimised(struct window *w, bool minimised) {
    if (w->minimised == minimised) return;
    for (w = window_root(w); w; w = dialog_of(w)) {
        damage_window(w);
        if (minimised) animate_close(w);
        else animate_open(w);
        w->minimised = minimised;
    }
    windows_changed();
    if (!minimised) on_desktop = false;
    update_focus();
}

void show_window(struct window *w) {
    set_workspace(w->workspace);
    set_minimised(w, false);
    raise_window(w);
}

/* ---- Workspaces: each window is on one, with its dialogs ------------------------------ */

void set_workspace(int number) {
    if (number == workspace) return;
    input_let_go();                             /* a window cannot be dragged along */
    workspace = number;
    on_desktop = false;
    windows_changed();
    add_damage(0, 0, screen.width, screen.height);
    update_focus();
}

void move_to_workspace(struct window *w, int number) {
    for (w = window_root(w); w; w = dialog_of(w)) {
        input_forget(w);
        if (!hidden(w)) damage_window(w);
        w->workspace = number;
        if (!hidden(w)) damage_window(w);
    }
    windows_changed();
    update_focus();
}

/* ---- Moving and resizing ---------------------------------------------------------------- */

void move_window(struct window *w, int x, int y) {
    if (y < TOP_BAR) y = TOP_BAR;               /* keep the title bar reachable */
    if (y > screen.height - 8) y = screen.height - 8;
    if (x == w->x && y == w->y) return;
    w->placed = false;
    if (!hidden(w)) damage_window(w);           /* where it was ... */
    w->goal.x += x - w->x;                      /* a new size that is on its way comes along */
    w->goal.y += y - w->y;
    w->x = x;
    w->y = y;
    if (!hidden(w)) damage_window(w);           /* ... and where it is now */
}

void replace_pixels(struct window *w, uint32_t *pixels, int width, int height) {
    if (!hidden(w)) damage_window(w);
    munmap(w->content.pixels, (size_t)w->content.width * (size_t)w->content.height * 4);
    w->content = (struct canvas){ pixels, width, height, width };
    w->content_old = (struct rect){ 0, 0, width, height };
    w->asked = false;
    if (w->has_goal) {
        /* The size we asked for, or on the way there an older one: the edges
           that should not move do not. */
        struct rect f = frame_rect(w), g = w->goal;
        w->x = w->goal_right ? g.x + g.w - f.w : g.x;
        w->y = w->goal_bottom ? g.y + g.h - f.h : g.y;
        if (w->y < TOP_BAR) w->y = TOP_BAR;
        if (f.w == g.w && f.h == g.h) w->has_goal = false;
    } else {
        w->zone = ZONE_FREE;                    /* the program chose this size */
    }
    if (!hidden(w)) damage_window(w);
    input_resized(w);
}

static int between(int value, int least, int most) {
    return value > most ? most : value < least ? least : value;
}

bool request_frame(struct window *w, struct rect frame, bool keep_right, bool keep_bottom) {
    if (!w->resizable) return false;
    w->placed = false;
    int width = between(frame.w - 2 * BORDER, MIN_W, screen.width - 2 * BORDER);
    int height = between(frame.h - TITLE_H - BORDER, MIN_H, screen.height - TOP_BAR - TITLE_H - BORDER);
    int w_now = width + 2 * BORDER, h_now = height + TITLE_H + BORDER;
    if (keep_right) frame.x += frame.w - w_now;
    if (keep_bottom) frame.y += frame.h - h_now;
    w->goal = (struct rect){ frame.x, frame.y, w_now, h_now };
    w->goal_right = keep_right;
    w->goal_bottom = keep_bottom;
    w->has_goal = w->asked = true;
    send_event(w, (struct window_event){ .type = EVENT_RESIZE, .x = width, .y = height });
    return true;
}

bool request_resize(struct window *w, int width, int height) {
    w->zone = ZONE_FREE;
    return request_frame(w, (struct rect){ w->x, w->y, width + 2 * BORDER, height + TITLE_H + BORDER }, false, false);
}

struct rect zone_rect(enum zone zone) {
    int half_w = screen.width / 2, high = work_bottom() - TOP_BAR, half_h = high / 2;
    struct rect r = { 0, TOP_BAR, screen.width, high };
    bool right = zone == ZONE_RIGHT || zone == ZONE_TOP_RIGHT || zone == ZONE_BOTTOM_RIGHT;
    if (zone != ZONE_FULL) r.w = half_w;
    if (right) r.x = screen.width - half_w;
    if (zone >= ZONE_TOP_LEFT) r.h = half_h;
    if (zone == ZONE_BOTTOM_LEFT || zone == ZONE_BOTTOM_RIGHT) r.y = work_bottom() - half_h;
    return r;
}

bool place_window(struct window *w, enum zone zone) {
    if (!w->resizable || w->owner) return false;
    if (zone == w->zone) return true;
    if (w->zone == ZONE_FREE) w->free = frame_rect(w);
    w->zone = zone;
    if (zone == ZONE_FREE) return request_frame(w, w->free, false, false);
    return request_frame(w, zone_rect(zone), zone_rect(zone).x > 0, false);
}

void work_area_changed(void) {
    for (struct window *w = bottom; w; w = w->next) {
        if (w->zone != ZONE_FREE) {
            request_frame(w, zone_rect(w->zone), zone_rect(w->zone).x > 0, false);
            continue;
        }
        /* One that opened before the dock was there comes out from under it.
           Where the user put one, it stays. */
        int over = w->y + frame_rect(w).h - work_bottom();
        if (w->placed && over > 0) {
            move_window(w, w->x, w->y - over);
            w->placed = true;
        }
    }
}
