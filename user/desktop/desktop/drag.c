/* Drag and drop: one window hands over something while the mouse button is
   held in it (DISPLAY_DRAG), and the window where the button is let go gets
   it.

   We keep the data. The windows on the way are told that something of this
   kind is over them, but not what it is. They say whether they would take
   it, but nobody waits for them: each EVENT_DRAG has a number, and only a
   "no" about the newest place stops the drop. (A tab needs a "yes".) */
#include "desktop.h"

#define LABEL_H    24
#define LABEL_MOST 260              /* pixels of text */
#define LABEL_AWAY 14               /* from the pointer */

static struct {
    bool on;
    struct window *from, *over;     /* over: it was told; NULL: nobody is under the pointer */
    int kind, fd, length;
    int x, y;
    int step;                       /* the number of the newest EVENT_DRAG */
    int answered;                   /* the newest one with an answer: */
    bool yes;
    char label[DISPLAY_TEXT_MAX];
} drag;

static struct rect label_rect(void) {
    int w = text_width(drag.label);
    if (w > LABEL_MOST) w = LABEL_MOST;
    return (struct rect){ drag.x + LABEL_AWAY, drag.y + LABEL_AWAY, w + 20, LABEL_H };
}

bool drag_is_on(void) {
    return drag.on;
}

int drag_step(void) {
    return drag.step;
}

void drag_begin(struct window *w, const struct display_message *m, int fd) {
    int x, y, copy = -1;
    bool may = (m->kind == DRAG_TEXT || m->kind == DRAG_FILES || m->kind == DRAG_TAB) && !login_screen && !drag.on;
    /* The button may be up already. */
    if (may && take_press(w, &x, &y)) copy = copy_text(fd, m->width);
    if (copy < 0) {
        send_event(w, (struct window_event){ .type = EVENT_DRAG_END });
        return;
    }
    drag.on = true;
    drag.from = w;
    drag.over = NULL;
    drag.kind = m->kind;
    drag.fd = copy;
    drag.length = m->width;
    drag.x = x;
    drag.y = y;
    snprintf(drag.label, sizeof(drag.label), "%s", m->text[0] ? m->text : m->kind == DRAG_TEXT ? "Text" : m->kind == DRAG_TAB ? "Tab" : "Files");
    damage_rect(label_rect());
    drag_mouse(x, y, true, 0);
}

/* The window whose drawing area is there, unless it waits for its dialog; or
   the icons on the wallpaper. */
static struct window *target_at(int x, int y) {
    struct window *w;
    int edges;
    enum part part = part_at(x, y, &w, &edges);
    if (part == PART_NONE) return icons_at(x, y);
    return part == PART_CONTENT && dialog_of(w) == NULL ? w : NULL;
}

void drag_mouse(int x, int y, bool held, int modifiers) {
    struct window *w = target_at(x, y);
    if (w && drag.kind == DRAG_TAB && w->version < 5) w = NULL;     /* it does not know what that is */
    if (x != drag.x || y != drag.y) {
        damage_rect(label_rect());
        drag.x = x;
        drag.y = y;
        damage_rect(label_rect());
    }
    if (w != drag.over) {
        if (drag.over) send_event(drag.over, (struct window_event){ .type = EVENT_DRAG_LEAVE });
        drag.over = w;
        drag.yes = false;
        drag.step++;                            /* no answer so far is about this window */
        damage_rect(label_rect());
    }
    if (w) {
        struct rect c = is_panel(w) ? panel_rect(w) : content_rect(w);
        struct window_event e = { .type = EVENT_DRAG, .x = x - c.x, .y = y - c.y, .modifiers = modifiers,
                                  .kind = drag.kind };
        bool refused = drag.answered == drag.step && !drag.yes;
        if (drag.kind == DRAG_TAB) refused = !drag.yes;     /* or it would be lost, for its window closes it */
        if (held) {
            drag.step++;
            send_event(w, e);
        } else if (!refused && w->drop_fd < 0) {    /* it has taken the one before */
            w->drop_fd = drag.fd;
            w->drop_length = drag.length;
            drag.fd = -1;
            drag.over = NULL;
            e.type = EVENT_DROP;
            if (!is_panel(w)) raise_window(w);
            send_event(w, e);
            drag_end(true, true);
            return;
        }
    }
    if (!held) drag_end(false, true);
}

void drag_end(bool dropped, bool let_go) {
    if (!drag.on) return;
    drag.on = false;
    damage_rect(label_rect());
    if (drag.fd >= 0) close(drag.fd);
    if (drag.over) send_event(drag.over, (struct window_event){ .type = EVENT_DRAG_LEAVE });
    if (drag.from) send_event(drag.from, (struct window_event){ .type = EVENT_DRAG_END, .key = dropped,
                                                                   .kind = let_go ? drag.kind : 0 });
    drag.from = drag.over = NULL;
}

void drag_answer(const struct window *w, int step, bool yes) {
    if (!drag.on || w != drag.over) return;
    drag.answered = step;
    if (yes != drag.yes) damage_rect(label_rect());
    drag.yes = yes;
}

/* What is dragged stays, even when the window it came from closes. */
void drag_forget(const struct window *w) {
    if (drag.over == w) drag.over = NULL;
    if (drag.from == w) drag.from = NULL;
}

static void draw_label(struct canvas *on, int ox, int oy) {
    struct rect l = label_rect();
    const struct theme *th = theme();
    canvas_round(on, l.x - ox, l.y - oy, l.w, l.h, 8, drag.yes ? th->accent : th->panel_dim, 255);
    canvas_round(on, l.x - ox + 1, l.y - oy + 1, l.w - 2, l.h - 2, 7, drag.yes ? th->accent : th->panel, 255);
    draw_text(on, l.x - ox + 10, l.y - oy, l.w - 20, l.h, drag.label, drag.yes ? th->accent_ink : th->panel_dim);
}

void draw_drag(struct canvas *on, int ox, int oy, struct rect r) {
    if (drag.on && rect_overlaps(label_rect(), r)) draw_label(on, ox, oy);
}

static void paint_label(struct canvas *on, int x, int y, const void *what) {
    const struct rect *l = what;
    draw_label(on, l->x + x, l->y + y);
}

void card_drag(struct rect r) {
    static struct layer label;
    struct rect l = label_rect();
    if (!drag.on || !rect_overlaps(l, r)) return;
    picture_size(&label, l.w, l.h);
    picture_paint(&label, (struct rect){ 0, 0, l.w, l.h }, paint_label, &l);    /* it is small */
    card_picture(&label, l.x, l.y, r, 255);
}
