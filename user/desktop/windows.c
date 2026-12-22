#include "desktop.h"
#include "utf8.h"

struct window *bottom, *focus;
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

/* ---- A window's parts ------------------------------------------------------------ */

struct rect frame_rect(const struct window *w) {
    return (struct rect){ w->x, w->y, w->content.width + 2 * BORDER, w->content.height + TITLE_H + BORDER };
}

struct rect content_rect(const struct window *w) {
    return (struct rect){ w->x + BORDER, w->y + TITLE_H, w->content.width, w->content.height };
}

struct rect close_box(const struct window *w) {
    struct rect f = frame_rect(w);
    return (struct rect){ f.x + f.w - BOX_SIZE - BOX_GAP, f.y + 4, BOX_SIZE, BOX_SIZE };
}

struct rect minimise_box(const struct window *w) {
    struct rect r = close_box(w);
    r.x -= BOX_SIZE + BOX_GAP;
    return r;
}

struct rect grip_rect(const struct window *w) {
    struct rect f = frame_rect(w);
    return (struct rect){ f.x + f.w - GRIP, f.y + f.h - GRIP, GRIP, GRIP };
}

/* ---- The pile --------------------------------------------------------------------- */

static struct window *top_window(void) {
    struct window *w = bottom;
    while (w && w->next) w = w->next;
    return w;
}

/* The top window that is not minimised has the keys. When that changes,
   both frames and the taskbar change colour, and the programs are told. */
static void update_focus(void) {
    struct window *now = NULL;
    for (struct window *w = bottom; w; w = w->next) if (!w->minimised) now = w;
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
    damage_bar();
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
        if (!w->minimised && rect_has(frame_rect(w), x, y)) hit = w;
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

struct window *window_add(int channel, const struct display_message *open, uint32_t *pixels) {
    struct window *w = calloc(1, sizeof(*w));
    if (w == NULL) return NULL;
    w->id = next_id++;
    w->channel = channel;
    size_t length = 0;                          /* as many whole characters as fit */
    for (size_t next; open->text[length] && (next = utf8_after(open->text, length)) < sizeof(w->title); ) length = next;
    memcpy(w->title, open->text, length);
    w->content = (struct canvas){ pixels, open->width, open->height, open->width };
    w->resizable = open->flags & WINDOW_RESIZABLE;
    w->owner = owner_for(channel, open);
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
    if (y > screen.height - f.h) y = screen.height - f.h;
    if (x > screen.width - f.w) x = screen.width - f.w;
    w->x = x < 0 ? 0 : x;
    w->y = y < TOP_BAR ? TOP_BAR : y;
    struct window *top = top_window();
    if (top && !(open->flags & WINDOW_BEHIND)) {
        top->next = w;                          /* a new window opens on top */
    } else {
        w->next = bottom;
        bottom = w;
    }
    damage_window(w);
    damage_bar();
    if (w->owner && w->owner->minimised) w->minimised = true;
    else if (w->owner) raise_window(w);         /* the two together, on top */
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
    if (dialog) dialog->owner = NULL;           /* it is on its own now */
    input_forget(w);
    unlink_window(w);
    if (!w->minimised) damage_window(w);
    damage_bar();
    if (focus == w) focus = NULL;
    update_focus();
    munmap(w->content.pixels, (size_t)w->content.width * (size_t)w->content.height * 4);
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
    if (top_window() == w && w->owner == NULL) return;
    for (w = window_root(w); w; w = dialog_of(w)) put_on_top(w);
    update_focus();
}

void set_minimised(struct window *w, bool minimised) {
    if (w->minimised == minimised) return;
    for (w = window_root(w); w; w = dialog_of(w)) {
        damage_window(w);
        w->minimised = minimised;
    }
    damage_bar();
    update_focus();
}

void move_window(struct window *w, int x, int y) {
    if (y < TOP_BAR) y = TOP_BAR;               /* keep the title bar reachable */
    if (y > screen.height - 8) y = screen.height - 8;
    if (x == w->x && y == w->y) return;
    if (!w->minimised) damage_window(w);        /* where it was ... */
    w->x = x;
    w->y = y;
    if (!w->minimised) damage_window(w);        /* ... and where it is now */
}

void replace_pixels(struct window *w, uint32_t *pixels, int width, int height) {
    if (!w->minimised) damage_window(w);
    munmap(w->content.pixels, (size_t)w->content.width * (size_t)w->content.height * 4);
    w->content = (struct canvas){ pixels, width, height, width };
    if (!w->minimised) damage_window(w);
}

bool request_resize(struct window *w, int width, int height) {
    if (!w->resizable) return false;
    int max_w = screen.width - 2 * BORDER, max_h = screen.height - TOP_BAR - TITLE_H - BORDER;
    if (width > max_w) width = max_w;
    if (height > max_h) height = max_h;
    if (width < MIN_W) width = MIN_W;
    if (height < MIN_H) height = MIN_H;
    send_event(w, (struct window_event){ .type = EVENT_RESIZE, .x = width, .y = height });
    return true;
}
