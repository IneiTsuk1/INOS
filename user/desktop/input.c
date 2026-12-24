#include "desktop.h"

static struct window *dragging;     /* the window whose title bar is held */
static struct window *sizing;       /* the window whose edge or corner is held */
static int sizing_edges;
static struct window *boxed;        /* the window whose close or minimise box is held */
static enum part box;
static struct window *mouse_owner;  /* a button went down in its drawing area: it gets
                                       the mouse until every button is up */
static int drag_dx, drag_dy;        /* where it was grabbed */
static int last_buttons, last_x, last_y;
static int modifiers;               /* the keys held: Shift, Ctrl ... */

void input_forget(const struct window *w) {
    light_box(NULL, PART_NONE, false);
    if (dragging == w) dragging = NULL;
    if (mouse_owner == w) mouse_owner = NULL;
    if (boxed == w) boxed = NULL;
    if (sizing == w) {
        damage_outline();
        outline.w = 0;
        sizing = NULL;
    }
}

bool take_press(const struct window *w, int *x, int *y) {
    if (mouse_owner != w || !(last_buttons & MOUSE_LEFT)) return false;
    mouse_owner = NULL;
    *x = last_x;
    *y = last_y;
    return true;
}

static void press(int x, int y) {
    struct window *w;
    int edges;
    enum part part = part_at(x, y, &w, &edges);
    if (login_screen) {
        if (part == PART_CONTENT) mouse_owner = w;
        return;
    }
    if (w == NULL) {
        if (y < TOP_BAR) click_taskbar(x, y);
        return;
    }
    raise_window(w);                            /* a click brings it to the front */
    /* While it waits for its dialog, it can only be moved and minimised. */
    if (dialog_of(w) && part != PART_TITLE && part != PART_MINIMISE) return;
    struct rect f = frame_rect(w);
    switch (part) {
    case PART_CLOSE: case PART_MINIMISE:        /* it works when let go */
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
        dragging = w;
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
}

/* Let go of an edge: ask the program for that size. */
static void end_sizing(void) {
    struct rect o = outline, f = frame_rect(sizing);
    damage_outline();
    outline.w = 0;
    if ((o.w != f.w || o.h != f.h) && request_resize(sizing, o.w - 2 * BORDER, o.h - TITLE_H - BORDER)) {
        if (sizing_edges & EDGE_LEFT) sizing->keep_right = f.x + f.w;
        if (sizing_edges & EDGE_TOP) sizing->keep_bottom = f.y + f.h;
    }
    sizing = NULL;
}

static void end_box(int x, int y) {
    struct window *w, *of = boxed;
    int edges;
    boxed = NULL;
    light_box(NULL, PART_NONE, false);
    if (part_at(x, y, &w, &edges) != box || w != of) return;    /* let go elsewhere: never mind */
    if (box == PART_CLOSE) send_close(of);
    else set_minimised(of, true);
}

/* The box under the pointer shows that it can be pressed. */
static void light(int x, int y, int buttons) {
    struct window *w;
    int edges;
    enum part part = part_at(x, y, &w, &edges);
    bool on_box = part == PART_CLOSE || part == PART_MINIMISE;
    if (boxed) light_box(on_box && w == boxed && part == box ? w : NULL, part, true);
    else light_box(on_box && buttons == 0 ? w : NULL, part, false);
}

static void handle_mouse(int x, int y, int buttons, int wheel) {
    bool pressed = (buttons & MOUSE_LEFT) && !(last_buttons & MOUSE_LEFT);
    last_buttons = buttons;
    last_x = x;
    last_y = y;
    if (drag_is_on()) {
        drag_mouse(x, y, buttons & MOUSE_LEFT, modifiers);
        return;
    }
    if (!login_screen && menu_mouse(x, y, buttons, pressed, dragging || sizing || boxed || mouse_owner)) return;
    if (pressed) {
        press(x, y);
    } else if (!(buttons & MOUSE_LEFT)) {
        dragging = NULL;
        if (sizing) end_sizing();
        if (boxed) end_box(x, y);
    } else if (dragging) {
        move_window(dragging, x - drag_dx, y - drag_dy);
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
    if (e->type == INPUT_KEY && e->state != INPUT_RELEASED && e->key != 0) {
        if (drag_is_on()) {
            if (e->key == 27) drag_end(false);  /* Esc: never mind */
        } else if (!login_screen && (e->key == KEY_MENU || menu_is_open())) {
            if (e->key != KEY_MENU || e->state == INPUT_PRESSED) menu_key(e->key);
        } else if (focus) {
            send_event(focus, (struct window_event){ .type = EVENT_KEY, .key = e->key, .modifiers = modifiers });
        }
    }
}
