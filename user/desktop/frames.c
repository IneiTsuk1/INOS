/* What the desktop draws around a window: the same for every program, which
   only ever draws inside it. */
#include "desktop.h"

static const struct window *lit;    /* the window whose box looks different */
static enum part lit_box;
static bool lit_held;

#define MAX_BOXES 3

/* ---- Where they are ---------------------------------------------------------------- */

struct rect frame_rect(const struct window *w) {
    return (struct rect){ w->x, w->y, w->content.width + 2 * BORDER, w->content.height + TITLE_H + BORDER };
}

struct rect content_rect(const struct window *w) {
    return (struct rect){ w->x + BORDER, w->y + TITLE_H, w->content.width, w->content.height };
}

struct rect grip_rect(const struct window *w) {
    struct rect f = frame_rect(w);
    return (struct rect){ f.x + f.w - GRIP, f.y + f.h - GRIP, GRIP, GRIP };
}

/* The boxes from the right: how many, with their places. */
static int boxes(const struct window *w, enum part kinds[MAX_BOXES], struct rect at[MAX_BOXES]) {
    struct rect f = frame_rect(w);
    int n = 0;
    if (login_screen) return 0;
    kinds[n++] = PART_CLOSE;
    if (w->owner == NULL && w->resizable) kinds[n++] = PART_MAXIMISE;
    if (w->owner == NULL) kinds[n++] = PART_MINIMISE;   /* a dialog goes with its window */
    for (int i = 0; i < n; i++) {
        at[i] = (struct rect){ f.x + f.w - (i + 1) * (BOX_SIZE + BOX_GAP), f.y + 4, BOX_SIZE, BOX_SIZE };
    }
    return n;
}

/* Which edges of the frame (x, y) is on or just outside; near a corner, both. */
static int edges_at(const struct window *w, int x, int y) {
    struct rect f = frame_rect(w), c = content_rect(w);
    int right = f.x + f.w, bottom = f.y + f.h, edges = 0;
    if (!w->resizable || login_screen) return 0;
    if (x < f.x - GRAB || x >= right + GRAB || y < f.y - GRAB || y >= bottom + GRAB) return 0;
    if (rect_has(grip_rect(w), x, y)) return EDGE_RIGHT | EDGE_BOTTOM;
    if (x < c.x) edges |= EDGE_LEFT;
    if (x >= c.x + c.w) edges |= EDGE_RIGHT;
    if (y < f.y + BORDER) edges |= EDGE_TOP;
    if (y >= c.y + c.h) edges |= EDGE_BOTTOM;
    if (edges == EDGE_LEFT || edges == EDGE_RIGHT) {
        if (y < f.y + GRIP) edges |= EDGE_TOP;
        if (y >= bottom - GRIP) edges |= EDGE_BOTTOM;
    } else if (edges == EDGE_TOP || edges == EDGE_BOTTOM) {
        if (x < f.x + GRIP) edges |= EDGE_LEFT;
        if (x >= right - GRIP) edges |= EDGE_RIGHT;
    }
    return edges;
}

enum part part_at(int x, int y, struct window **found, int *edges) {
    enum part part = PART_NONE;
    *found = NULL;
    *edges = 0;
    for (struct window *w = bottom; w; w = w->next) {   /* the last one that is there is on top */
        if (hidden(w)) continue;
        int e = y >= TOP_BAR ? edges_at(w, x, y) : 0;
        if (e == 0 && !rect_has(frame_rect(w), x, y)) continue;
        *found = w;
        *edges = e;
        part = e ? PART_EDGE : rect_has(content_rect(w), x, y) ? PART_CONTENT
             : y < w->y + TITLE_H ? PART_TITLE : PART_NONE;
        enum part kinds[MAX_BOXES];
        struct rect at[MAX_BOXES];
        for (int i = boxes(w, kinds, at) - 1; i >= 0; i--) if (rect_has(at[i], x, y)) part = kinds[i];
    }
    return part;
}

/* ---- Drawing them -------------------------------------------------------------------- */

void damage_frame(const struct window *w) {
    struct rect f = frame_rect(w);
    if (hidden(w)) return;
    add_damage(f.x, f.y, f.w, TITLE_H);
    add_damage(f.x, f.y + TITLE_H, BORDER, f.h - TITLE_H);
    add_damage(f.x + f.w - BORDER, f.y + TITLE_H, BORDER, f.h - TITLE_H);
    add_damage(f.x, f.y + f.h - BORDER, f.w, BORDER);
}

static void damage_boxes(const struct window *w) {
    enum part kinds[MAX_BOXES];
    struct rect at[MAX_BOXES];
    for (int i = hidden(w) ? 0 : boxes(w, kinds, at); i > 0; i--) damage_rect(at[i - 1]);
}

void light_box(const struct window *w, enum part box, bool held) {
    if (w == NULL) box = PART_NONE;
    if (box == PART_NONE) w = NULL;
    if (w == lit && box == lit_box && held == lit_held) return;
    if (lit) damage_boxes(lit);
    lit = w;
    lit_box = box;
    lit_held = held;
    if (lit) damage_boxes(lit);
}

/* A colour, a quarter of the way to another. */
static uint32_t towards(uint32_t colour, uint32_t other) {
    uint32_t mixed = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        mixed |= (((colour >> shift & 0xFF) * 3 + (other >> shift & 0xFF)) / 4) << shift;
    }
    return mixed;
}

/* The frame and the shadow, without the drawing area. The canvas is a part
   of the screen whose top left corner is at (ox, oy). */
void draw_frame(struct canvas *on, const struct window *w, int ox, int oy) {
    struct rect f = frame_rect(w), at[MAX_BOXES];
    enum part kinds[MAX_BOXES];
    const struct theme *th = theme();
    int x = f.x - ox, y = f.y - oy, n = boxes(w, kinds, at);
    canvas_fill_alpha(on, x + SHADOW, y + f.h, f.w, SHADOW, RGB(0, 0, 0), 90);
    canvas_fill_alpha(on, x + f.w, y + SHADOW, SHADOW, f.h - SHADOW, RGB(0, 0, 0), 90);
    uint32_t frame = w == focus ? th->accent : th->frame;
    canvas_fill(on, x, y, f.w, TITLE_H, frame);
    canvas_fill(on, x, y + TITLE_H, BORDER, f.h - TITLE_H, frame);
    canvas_fill(on, x + f.w - BORDER, y + TITLE_H, BORDER, f.h - TITLE_H, frame);
    canvas_fill(on, x, y + f.h - BORDER, f.w, BORDER, frame);
    int left = login_screen || w->owner ? 10 : 28;
    if (left == 28) draw_icon(on, x + 6, y + (TITLE_H - 16) / 2, 16, w->icon);
    draw_text(on, x + left, y, (n ? at[n - 1].x - f.x : f.w) - BOX_GAP - left, TITLE_H, w->title,
              w == focus ? th->accent_ink : th->frame_ink);
    for (int i = 0; i < n; i++) {
        int bx = at[i].x - ox, by = at[i].y - oy;
        uint32_t paper = kinds[i] == PART_CLOSE ? th->close : th->box, ink = th->frame_ink;
        if (w == lit && kinds[i] == lit_box) paper = towards(paper, lit_held ? RGB(0, 0, 0) : RGB(255, 255, 255));
        canvas_fill(on, bx, by, BOX_SIZE, BOX_SIZE, paper);
        if (kinds[i] == PART_CLOSE) {
            canvas_line(on, bx + 4, by + 4, bx + 11, by + 11, ink);
            canvas_line(on, bx + 11, by + 4, bx + 4, by + 11, ink);
        } else if (kinds[i] == PART_MAXIMISE) {
            /* A window; or two, when it can go back to its own size. */
            int s = w->zone == ZONE_FREE ? 8 : 6, top = by + 12 - s;
            if (s == 6) canvas_fill(on, bx + 6, by + 4, 6, 6, ink);
            if (s == 6) canvas_fill(on, bx + 4, top, 7, 1, paper);
            canvas_fill(on, bx + 4, top, s, s, ink);
            canvas_fill(on, bx + 5, top + 2, s - 2, s - 3, paper);
        } else {
            canvas_fill(on, bx + 4, by + 11, 8, 2, ink);
        }
    }
}

/* The resize corner, over the drawing area: three short diagonal lines. */
void draw_grip(struct canvas *on, const struct window *w, int ox, int oy) {
    if (!w->resizable) return;
    struct rect g = grip_rect(w);
    int x1 = g.x + GRIP - 2 - ox, y1 = g.y + GRIP - 2 - oy;
    for (int i = 3; i <= 11; i += 4) {
        canvas_line(on, x1 - i, y1, x1, y1 - i, RGB(30, 41, 59));
        canvas_line(on, x1 - i + 1, y1, x1, y1 - i + 1, RGB(203, 213, 225));
    }
}
