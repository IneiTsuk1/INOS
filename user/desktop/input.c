#include "desktop.h"

static struct window *dragging;     /* the window whose title bar is held */
static struct window *sizing;       /* the window whose resize corner is held */
static struct window *mouse_owner;  /* a button went down in its drawing area: it gets
                                       the mouse until every button is up */
static int drag_dx, drag_dy;        /* where it was grabbed */
static int last_buttons;
static int modifiers;               /* the keys held: Shift, Ctrl ... */

void input_forget(const struct window *w) {
    if (dragging == w) dragging = NULL;
    if (mouse_owner == w) mouse_owner = NULL;
    if (sizing == w) {
        damage_outline();
        outline.w = 0;
        sizing = NULL;
    }
}

static void press(int x, int y) {
    struct window *w = window_at(x, y);
    if (login_screen) {
        if (w && rect_has(content_rect(w), x, y)) mouse_owner = w;
        return;
    }
    if (w == NULL) {
        if (y < TOP_BAR) click_taskbar(x, y);
        return;
    }
    raise_window(w);                            /* a click brings it to the front */
    struct rect f = frame_rect(w);
    bool waits = dialog_of(w) != NULL;          /* for its dialog: only its title bar works */
    if (rect_has(close_box(w), x, y)) {
        if (!waits) send_close(w);
    } else if (rect_has(minimise_box(w), x, y)) {
        set_minimised(w, true);
    } else if (waits && y >= f.y + TITLE_H) {
        return;
    } else if (w->resizable && rect_has(grip_rect(w), x, y)) {
        sizing = w;
        outline = f;
        drag_dx = f.x + f.w - x;                /* from the pointer to the corner */
        drag_dy = f.y + f.h - y;
        damage_outline();
    } else if (y < f.y + TITLE_H) {
        dragging = w;
        drag_dx = x - f.x;
        drag_dy = y - f.y;
    } else if (rect_has(content_rect(w), x, y)) {
        mouse_owner = w;
    }
}

static void stretch_outline(int x, int y) {
    int w = x + drag_dx - outline.x, h = y + drag_dy - outline.y;
    if (w < MIN_W + 2 * BORDER) w = MIN_W + 2 * BORDER;
    if (h < MIN_H + TITLE_H + BORDER) h = MIN_H + TITLE_H + BORDER;
    if (w == outline.w && h == outline.h) return;
    damage_outline();                           /* where it was ... */
    outline.w = w;
    outline.h = h;
    damage_outline();                           /* ... and where it is now */
}

static void handle_mouse(int x, int y, int buttons, int wheel) {
    bool pressed = (buttons & MOUSE_LEFT) && !(last_buttons & MOUSE_LEFT);
    last_buttons = buttons;
    if (!login_screen && menu_mouse(x, y, buttons, pressed, dragging || sizing || mouse_owner)) return;
    if (pressed) {
        press(x, y);
    } else if (!(buttons & MOUSE_LEFT)) {
        dragging = NULL;
        if (sizing) {                           /* let go: resize to the outline */
            damage_outline();
            request_resize(sizing, outline.w - 2 * BORDER, outline.h - TITLE_H - BORDER);
            outline.w = 0;
            sizing = NULL;
        }
    } else if (dragging) {
        move_window(dragging, x - drag_dx, y - drag_dy);
    } else if (sizing) {
        stretch_outline(x, y);
    }

    /* Tell the program. While a button that went down in its window is
       held, that window gets every movement, even outside it, so a drag
       that leaves the window still ends there. Otherwise the window with
       the keys gets movements over its drawing area. */
    struct window *to = mouse_owner;
    if (to == NULL && focus && window_at(x, y) == focus && rect_has(content_rect(focus), x, y)) to = focus;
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
        if (!login_screen && (e->key == KEY_MENU || menu_is_open())) {
            if (e->key != KEY_MENU || e->state == INPUT_PRESSED) menu_key(e->key);
        } else if (focus) {
            send_event(focus, (struct window_event){ .type = EVENT_KEY, .key = e->key, .modifiers = modifiers });
        }
    }
}
