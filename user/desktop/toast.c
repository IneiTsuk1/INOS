/* toast: a new notification pops up at the top right for a few seconds. A
   click shows the window of who sent it. Nothing pops up while quick settings
   are open, which list them all, or if the user wants quiet. The desktop
   starts it (user/desktop/desktop/shell.c), and puts glass under it. */
#include "libc.h"
#include "notice.h"
#include "panel.h"
#include "settings.h"

#define W        340
#define H        (NOTICE_H + 10)
#define SHOW_MS  6000
#define OLD_S    10                 /* it came before we did: too late to pop up */

static int panel;
static struct canvas canvas;
static struct display_message newest;       /* id 0: there is none */
static int shown_id;

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void keep_first(const struct display_message *m, void *context) {
    (void)context;
    if (newest.id == 0) newest = *m;
}

static void show(bool yes) {
    struct display_message m = { .type = DISPLAY_SHOW, .id = PANEL_TOAST, .key = yes };
    panel_ask(panel, &m, NULL, NULL);
}

static void draw(bool lit) {
    canvas_clear(&canvas, 0, 0, W, H);
    notice_draw(&canvas, 8, 8, W - 16, &newest, lit);
    window_update(panel, 0, 0, W, H);
}

int main(void) {
    panel = panel_open(PANEL_TOAST, W, H, 0);
    if (panel < 0) {
        fprintf(stderr, "toast: the desktop starts this (%s)\n", strerror(errno));
        return 1;
    }
    canvas = (struct canvas){ window_map(panel, W, H), W, H, W };
    canvas_keep_alpha();
    canvas_clear(&canvas, 0, 0, W, H);
    window_update(panel, 0, 0, W, H);
    int64_t until = 0;                          /* 0: it does not show */
    bool under = false;                         /* the pointer is on it: it stays */
    for (int held = 0;;) {
        struct window_event e;
        int64_t left = until && !under ? until - now_ms() : 60000;
        int got = left > 0 ? window_event(panel, &e, (uint64_t)left) : 0;
        if (got < 0) return 1;
        if (got == 0) {
            if (until && !under && now_ms() >= until) {
                show(false);
                until = 0;
            }
            continue;
        }
        if (e.type == EVENT_CLOSE) return 0;
        if (e.type == EVENT_FOCUS && e.key == 0) held = 0;
        if (e.type == EVENT_THEME && until) draw(under);
        if (e.type == PANEL_CHANGED) {
            struct display_message list = { .type = DISPLAY_LIST }, m = { .type = DISPLAY_NOTICES };
            newest.id = 0;
            if (panel_ask(panel, &list, NULL, NULL) < 0 || panel_ask(panel, &m, keep_first, NULL) < 0) continue;
            bool listed = list.flags & LIST_QUICK;
            if (until && (listed || newest.id != shown_id)) {
                show(false);                    /* it was dismissed, or a newer one comes */
                until = 0;
                under = false;
            }
            if (newest.id <= shown_id) continue;
            shown_id = newest.id;
            if (listed || newest.x > OLD_S || setting_is_on(DESKTOP_FILE, "quiet", false)) continue;
            draw(false);
            show(true);
            until = now_ms() + SHOW_MS;
        }
        if (e.type == EVENT_MOUSE || e.type == PANEL_LEAVE) {
            bool on = e.type == EVENT_MOUSE;
            if (on != under && until) draw(on);
            if (under && !on) until = until ? now_ms() + SHOW_MS / 3 : 0;
            under = on && until;
            if (on && (e.buttons & MOUSE_LEFT) && !(held & MOUSE_LEFT) && until) {
                struct display_message m = { .type = DISPLAY_DISMISS, .id = shown_id, .key = 1 };
                panel_ask(panel, &m, NULL, NULL);
            }
            held = on ? e.buttons : 0;
        }
    }
}
