#include "desktop.h"

#define DOUBLE_US 400000
#define DRAG_AWAY 4                 /* pixels: less is a click by an unsteady hand */

static struct window *dragging;     /* the window whose title bar is held */
static struct window *sizing;       /* the window whose edge or corner is held */
static int sizing_edges;
static struct window *boxed;        /* the window whose close or minimise box is held */
static enum part box;
static struct window *mouse_owner;  /* a button went down in its drawing area: it gets
                                       the mouse until every button is up */
static int drag_dx, drag_dy;        /* where it was grabbed */
static struct rect drag_from;       /* the frame to go back to after a zone */
static bool drag_moved;             /* far enough to mean it */
static enum zone snap;              /* where the window goes if it is let go now */
static struct window *title_clicked;    /* for double clicks */
static int64_t title_time;
static int last_buttons, last_x, last_y;
static int modifiers;               /* the keys held: Shift, Ctrl ... */

/* The outline of the part of the screen that the window would fill. */
static void show_snap(enum zone zone) {
    if (zone == snap) return;
    damage_outline();
    snap = zone;
    outline = zone == ZONE_FREE ? (struct rect){ 0 } : zone_rect(zone);
    damage_outline();
}

void input_forget(const struct window *w) {
    light_box(NULL, PART_NONE, false);
    if (dragging == w) {
        show_snap(ZONE_FREE);
        dragging = NULL;
    }
    if (mouse_owner == w) mouse_owner = NULL;
    if (boxed == w) boxed = NULL;
    if (title_clicked == w) title_clicked = NULL;
    if (sizing == w) {
        damage_outline();
        outline.w = 0;
        sizing = NULL;
    }
}

bool take_press(const struct window *w, int *x, int *y) {
    if (!(last_buttons & MOUSE_LEFT) || (mouse_owner != w && !panel_take_press(w))) return false;
    mouse_owner = NULL;
    *x = last_x;
    *y = last_y;
    return true;
}

void input_let_go(void) {
    if (dragging) input_forget(dragging);
    if (sizing) input_forget(sizing);
}

static void press(int x, int y) {
    struct window *w;
    int edges;
    enum part part = part_at(x, y, &w, &edges);
    if (login_screen) {
        if (part == PART_CONTENT) mouse_owner = w;
        return;
    }
    if (w == NULL) return;
    raise_window(w);                            /* a click brings it to the front */
    /* While it waits for its dialog, it can only be moved and minimised. */
    if (dialog_of(w) && part != PART_TITLE && part != PART_MINIMISE) return;
    if (part != PART_TITLE) title_clicked = NULL;
    struct rect f = frame_rect(w);
    switch (part) {
    case PART_CLOSE: case PART_MAXIMISE: case PART_MINIMISE:        /* it works when let go */
        boxed = w;
        box = part;
        light_box(w, part, true);
        break;
    case PART_EDGE:
        sizing = w;
        sizing_edges = edges;
        outline = f;
        drag_dx = (edges & EDGE_LEFT ? f.x : f.x + f.w) - x;    /* from the pointer to the edge */
        drag_dy = (edges & EDGE_TOP ? f.y : f.y + f.h) - y;
        damage_outline();
        break;
    case PART_TITLE:
        if (title_clicked == w && now_us() - title_time < DOUBLE_US && dialog_of(w) == NULL) {
            title_clicked = NULL;               /* a double click */
            place_window(w, w->zone == ZONE_FREE ? ZONE_FULL : ZONE_FREE);
            break;
        }
        title_clicked = w;
        title_time = now_us();
        dragging = w;
        drag_moved = false;
        drag_from = w->zone == ZONE_FREE ? f : w->free;
        drag_dx = x - f.x;
        drag_dy = y - f.y;
        break;
    case PART_CONTENT:
        mouse_owner = w;
        break;
    case PART_NONE:
        break;
    }
}

static void request_edges(void) {
    request_frame(sizing, outline, sizing_edges & EDGE_LEFT, sizing_edges & EDGE_TOP);
}

/* Move the edges that are held to the pointer, as far as a window may shrink. */
static void stretch_outline(int x, int y) {
    const int min_w = MIN_W + 2 * BORDER, min_h = MIN_H + TITLE_H + BORDER;
    int left = outline.x, top = outline.y, right = left + outline.w, low = top + outline.h;
    x += drag_dx;
    y += drag_dy;
    if (y < TOP_BAR) y = TOP_BAR;
    if (sizing_edges & EDGE_LEFT) left = x < right - min_w ? x : right - min_w;
    if (sizing_edges & EDGE_RIGHT) right = x > left + min_w ? x : left + min_w;
    if (sizing_edges & EDGE_TOP) top = y < low - min_h ? y : low - min_h;
    if (sizing_edges & EDGE_BOTTOM) low = y > top + min_h ? y : top + min_h;
    struct rect now = { left, top, right - left, low - top };
    if (memcmp(&now, &outline, sizeof(now)) == 0) return;
    damage_outline();                           /* where it was ... */
    outline = now;
    damage_outline();                           /* ... and where it is now */
    sizing->zone = ZONE_FREE;
    /* The window follows, one size at a time: as fast as its program draws. */
    if (!sizing->asked) request_edges();
}

/* The window whose edge is held has drawn a size. If the pointer has moved on
   since, ask for the next. */
void input_resized(struct window *w) {
    if (w == dragging) {                        /* it came out of a zone: hold it in the same place */
        drag_dx = last_x - w->x;
        drag_dy = last_y - w->y;
    }
    struct rect f = frame_rect(w);
    if (w == sizing && (f.w != outline.w || f.h != outline.h)) request_edges();
}

/* Moving a window by its title bar. */
static void drag_window(int x, int y) {
    struct window *w = dragging;
    if (!drag_moved && abs(x - drag_dx - w->x) <= DRAG_AWAY && abs(y - drag_dy - w->y) <= DRAG_AWAY) return;
    if (!drag_moved) title_clicked = NULL;
    drag_moved = true;
    if (w->zone != ZONE_FREE) {                 /* its own size again, still under the pointer */
        w->zone = ZONE_FREE;
        int from_left = (int)((int64_t)drag_dx * drag_from.w / frame_rect(w).w);
        request_frame(w, (struct rect){ w->x + drag_dx - from_left, w->y, drag_from.w, drag_from.h }, false, false);
    }
    move_window(w, x - drag_dx, y - drag_dy);
    enum zone zone = ZONE_FREE;
    int corner = (screen.height - TOP_BAR) / 4;
    if (x <= 1) zone = y < TOP_BAR + corner ? ZONE_TOP_LEFT : y >= screen.height - corner ? ZONE_BOTTOM_LEFT : ZONE_LEFT;
    else if (x >= screen.width - 2) zone = y < TOP_BAR + corner ? ZONE_TOP_RIGHT
                                         : y >= screen.height - corner ? ZONE_BOTTOM_RIGHT : ZONE_RIGHT;
    else if (y <= 1) zone = ZONE_FULL;
    show_snap(w->resizable && w->owner == NULL && dialog_of(w) == NULL ? zone : ZONE_FREE);
}

static void end_dragging(void) {
    struct window *w = dragging;
    enum zone zone = snap;
    show_snap(ZONE_FREE);
    dragging = NULL;
    if (zone == ZONE_FREE) return;
    place_window(w, zone);
    w->free = drag_from;
}

/* Let go of an edge: ask the program for that size. */
static void end_sizing(void) {
    struct rect f = frame_rect(sizing);
    if (sizing->asked || outline.w != f.w || outline.h != f.h) request_edges();
    damage_outline();
    outline.w = 0;
    sizing = NULL;
}

static void end_box(int x, int y) {
    struct window *w, *of = boxed;
    int edges;
    boxed = NULL;
    light_box(NULL, PART_NONE, false);
    if (part_at(x, y, &w, &edges) != box || w != of) return;    /* let go elsewhere: never mind */
    if (box == PART_CLOSE) send_close(of);
    else if (box == PART_MAXIMISE) place_window(of, of->zone == ZONE_FREE ? ZONE_FULL : ZONE_FREE);
    else set_minimised(of, true);
}

/* The box under the pointer shows that it can be pressed. */
static void light(int x, int y, int buttons) {
    struct window *w;
    int edges;
    enum part part = part_at(x, y, &w, &edges);
    bool on_box = part == PART_CLOSE || part == PART_MAXIMISE || part == PART_MINIMISE;
    if (boxed) light_box(on_box && w == boxed && part == box ? w : NULL, part, true);
    else light_box(on_box && buttons == 0 ? w : NULL, part, false);
}

static void handle_mouse(int x, int y, int buttons, int wheel) {
    bool pressed = (buttons & MOUSE_LEFT) && !(last_buttons & MOUSE_LEFT);
    last_buttons = buttons;
    shortcut_mouse(buttons);
    last_x = x;
    last_y = y;
    if (drag_is_on()) {
        drag_mouse(x, y, buttons & MOUSE_LEFT, modifiers);
        return;
    }
    if (panel_mouse(x, y, buttons, wheel, modifiers, dragging || sizing || boxed || mouse_owner)) {
        light_box(NULL, PART_NONE, false);
        return;
    }
    if (pressed) {
        press(x, y);
    } else if (!(buttons & MOUSE_LEFT)) {
        if (dragging) end_dragging();
        if (sizing) end_sizing();
        if (boxed) end_box(x, y);
    } else if (dragging) {
        drag_window(x, y);
    } else if (sizing) {
        stretch_outline(x, y);
    }
    light(x, y, buttons);

    /* Tell the program. While a button that went down in its window is
       held, that window gets every movement, even outside it, so a drag
       that leaves the window still ends there. Otherwise the window with
       the keys gets movements over its drawing area, but not with a button
       that went down somewhere else: it would take that for a click. */
    struct window *to = mouse_owner;
    if (to == NULL && !(buttons & MOUSE_LEFT) && focus && window_at(x, y) == focus &&
        rect_has(content_rect(focus), x, y)) to = focus;
    if (to) {
        struct rect c = content_rect(to);
        send_event(to, (struct window_event){ .type = EVENT_MOUSE, .x = x - c.x, .y = y - c.y, .buttons = buttons,
                                             .modifiers = modifiers });
    }
    /* The wheel is for the window under the pointer, whichever has the keys. */
    struct window *under = mouse_owner ? mouse_owner : window_at(x, y);
    if (wheel && under && dialog_of(under) == NULL && rect_has(content_rect(under), x, y)) {
        struct rect c = content_rect(under);
        send_event(under, (struct window_event){ .type = EVENT_WHEEL, .x = x - c.x, .y = y - c.y,
                                                 .buttons = buttons, .wheel = wheel, .modifiers = modifiers });
    }
    if (buttons == 0) mouse_owner = NULL;
}

void handle_input(const struct input_event *e) {
    if (e->type == INPUT_MOUSE) {
        handle_mouse(e->x, e->y, (int)e->buttons, e->wheel);
        return;
    }
    if (e->type == INPUT_KEY) modifiers = (int)e->modifiers;
    if (e->type == INPUT_KEY && !login_screen && !drag_is_on() && shortcut_key(e)) return;
    if (e->type == INPUT_KEY && e->state != INPUT_RELEASED && e->key != 0) {
        if (drag_is_on()) {
            if (e->key == 27) drag_end(false, false);  /* Esc: never mind */
        } else if (!popup_key(e->key)) {
            if (focus) send_event(focus, (struct window_event){ .type = EVENT_KEY, .key = e->key, .modifiers = modifiers });
            else if (!login_screen) icons_key(e->key, modifiers);
        }
    }
}
