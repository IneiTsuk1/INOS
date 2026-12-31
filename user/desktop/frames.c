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
        at[i] = (struct rect){ f.x + f.w - (i + 1) * (BOX_SIZE + BOX_GAP), f.y + (TITLE_H - BOX_SIZE) / 2, BOX_SIZE,
                                 BOX_SIZE };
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

void damage_frame(struct window *w) {
    struct rect f = frame_rect(w);
    w->frame_old = true;
    if (hidden(w)) return;
    add_damage(f.x, f.y, f.w, TITLE_H);
    add_damage(f.x, f.y + TITLE_H, BORDER, f.h - TITLE_H);
    add_damage(f.x + f.w - BORDER, f.y + TITLE_H, BORDER, f.h - TITLE_H);
    add_damage(f.x, f.y + f.h - RADIUS, f.w, RADIUS);       /* with the corners inside it */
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

int frame_look(const struct window *w) {
    int box = w == lit ? 2 * (int)lit_box + lit_held : 0;
    return (int)w->zone | (w == focus) << 4 | (w->owner != NULL) << 5 | w->resizable << 6 | box << 8;
}

/* A colour, a quarter of the way to another. */
static uint32_t towards(uint32_t colour, uint32_t other) {
    uint32_t mixed = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        mixed |= (((colour >> shift & 0xFF) * 3 + (other >> shift & 0xFF)) / 4) << shift;
    }
    return mixed;
}

/* The part `r` of a frame `f`: a line around it, then its colour. */
static void draw_part(struct canvas *on, struct rect f, struct rect r, int radius, uint32_t line, uint32_t colour) {
    struct canvas part = canvas_part(on, r.x, r.y, r.w, r.h);
    int x = f.x - (r.x > 0 ? r.x : 0), y = f.y - (r.y > 0 ? r.y : 0);
    if (part.width == 0) return;
    canvas_round(&part, x, y, f.w, f.h, radius, line, 255);
    canvas_round(&part, x + 1, y + 1, f.w - 2, f.h - 2, radius ? radius - 1 : 0, colour, 255);
}

static void draw_box(struct canvas *on, const struct window *w, enum part kind, int x, int y) {
    const struct theme *th = theme();
    uint32_t ink = w == focus ? th->title_ink : th->frame_ink;
    bool under = w == lit && kind == lit_box;
    if (kind == PART_CLOSE) {                   /* a red dot; with a cross when the pointer is there */
        uint32_t red = under && lit_held ? towards(th->close, RGB(0, 0, 0)) : th->close;
        int inset = under ? 0 : 2;
        canvas_round(on, x + inset, y + inset, BOX_SIZE - 2 * inset, BOX_SIZE - 2 * inset, under ? 5 : BOX_SIZE, red, 255);
        if (!under) return;
        for (int i = 0; i < 2; i++) {
            canvas_line(on, x + 4 + i, y + 4, x + 10 + i, y + 10, RGB(255, 255, 255));
            canvas_line(on, x + 10 + i, y + 4, x + 4 + i, y + 10, RGB(255, 255, 255));
        }
        return;
    }
    if (under) canvas_round(on, x, y, BOX_SIZE, BOX_SIZE, 5, lit_held ? towards(th->box, th->accent) : th->box, 255);
    if (kind == PART_MINIMISE) {
        canvas_fill(on, x + 4, y + 8, 8, 1, ink);
        return;
    }
    /* A window; or two, when it can go back to its own size. */
    bool two = w->zone != ZONE_FREE;
    int s = two ? 7 : 9, left = two ? x + 3 : x + 4, top = two ? y + 6 : y + 4;
    if (two) {
        canvas_fill(on, left + 3, top - 3, s, 1, ink);
        canvas_fill(on, left + 2 + s, top - 3, 1, s, ink);
    }
    canvas_fill(on, left, top, s, 1, ink);
    canvas_fill(on, left, top + s - 1, s, 1, ink);
    canvas_fill(on, left, top, 1, s, ink);
    canvas_fill(on, left + s - 1, top, 1, s, ink);
}

/* The frame and the shadow, without the drawing area. The canvas is a part
   of the screen whose top left corner is at (ox, oy). A window that fills the
   screen has neither shadow nor round corners. */
void draw_frame(struct canvas *on, const struct window *w, int ox, int oy) {
    struct rect f = frame_rect(w), at[MAX_BOXES];
    enum part kinds[MAX_BOXES];
    const struct theme *th = theme();
    int radius = w->zone == ZONE_FULL ? 0 : RADIUS, n = boxes(w, kinds, at);
    if (radius) draw_shadow(on, f, ox, oy);
    uint32_t colour = w == focus ? th->title : th->frame, line = w == focus ? th->accent : th->edge;
    f.x -= ox;
    f.y -= oy;
    const struct rect parts[] = {
        { f.x, f.y, f.w, TITLE_H }, { f.x, f.y + TITLE_H, BORDER, f.h - TITLE_H - RADIUS },
        { f.x + f.w - BORDER, f.y + TITLE_H, BORDER, f.h - TITLE_H - RADIUS }, { f.x, f.y + f.h - RADIUS, f.w, RADIUS },
    };
    for (int i = 0; i < 4; i++) draw_part(on, f, parts[i], radius, line, colour);
    int left = login_screen || w->owner ? 12 : 32;
    if (left == 32) icon_draw(on, f.x + 9, f.y + (TITLE_H - 16) / 2, 16, w->icon);
    draw_text(on, f.x + left, f.y, (n ? at[n - 1].x - ox - f.x : f.w) - BOX_GAP - left, TITLE_H, w->title,
              w == focus ? th->title_ink : th->frame_ink);
    for (int i = 0; i < n; i++) draw_box(on, w, kinds[i], at[i].x - ox, at[i].y - oy);
}

/* The bottom corners of the drawing area, left (0) and right (1). They are
   round too, so that the border is as thick there as everywhere else. */
static struct rect inner_corner(const struct window *w, int right) {
    struct rect c = content_rect(w);
    return (struct rect){ right ? c.x + c.w - INNER_RADIUS : c.x, c.y + c.h - INNER_RADIUS, INNER_RADIUS, INNER_RADIUS };
}

bool over_content(const struct window *w, struct rect r) {
    if (w->resizable && rect_overlaps(grip_rect(w), r)) return true;
    return w->zone != ZONE_FULL && (rect_overlaps(inner_corner(w, 0), r) || rect_overlaps(inner_corner(w, 1), r));
}

/* What is over the drawing area: its corners, in the frame's colour, and the
   resize corner, two short diagonal lines. */
void draw_over_content(struct canvas *on, const struct window *w, int ox, int oy) {
    uint32_t colour = w == focus ? theme()->title : theme()->frame;
    struct rect c = content_rect(w);
    for (int right = 0; right < 2 && w->zone != ZONE_FULL; right++) {
        struct rect r = inner_corner(w, right);
        for (int y = r.y; y < r.y + r.h; y++) {
            for (int x = r.x; x < r.x + r.w; x++) {
                int outside = 255 - canvas_round_cover(x - c.x, y - c.y, c.w, c.h, INNER_RADIUS);
                if (outside) canvas_fill_alpha(on, x - ox, y - oy, 1, 1, colour, outside);
            }
        }
    }
    if (!w->resizable) return;
    struct rect g = grip_rect(w);
    int x1 = g.x + GRIP - 6 - ox, y1 = g.y + GRIP - 6 - oy;
    for (int i = 3; i <= 7; i += 4) canvas_line(on, x1 - i, y1, x1, y1 - i, theme()->dim);
}
