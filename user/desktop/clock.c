/* clock [-b]: the time and date in a small window at the top right.
   With -b it opens behind the other windows, as the desktop does when it
   starts. */
#include "gui.h"
#include "canvas.h"
#include "font.h"
#include "theme.h"

#define W 220
#define H 84

int main(int argc, char **argv) {
    bool behind = argc > 1 && strcmp(argv[1], "-b") == 0;
    int window = window_create_at(1030, 50, W, H, "Clock", behind ? WINDOW_BEHIND : 0);
    uint32_t *pixels = window < 0 ? NULL : window_map(window, W, H);
    if (pixels == NULL) {
        print_error("clock: no desktop (type desktop first)\n");
        return 1;
    }
    struct canvas c = { pixels, W, H, W };
    time_t shown = 0;
    for (;;) {
        time_t now = time(NULL);
        if (now != shown) {
            char text[32];
            struct tm t;
            shown = now;
            localtime_r(&now, &t);
            canvas_fill(&c, 0, 0, W, H, theme()->panel);
            strftime(text, sizeof(text), "%H:%M:%S", &t);
            font_draw(&c, (W - font_width("00:00:00", 42)) / 2, 5, text, theme()->panel_ink, 42);
            strftime(text, sizeof(text), "%Y-%m-%d", &t);
            font_draw(&c, (W - font_width(text, 13)) / 2, 58, text, theme()->panel_dim, 13);
            window_update(window, 0, 0, W, H);
        }
        /* Until the next second starts, or something happens. */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        struct window_event e;
        if (window_event(window, &e, 1000 - (uint64_t)ts.tv_nsec / 1000000) != 1) continue;
        if (e.type == EVENT_CLOSE) return 0;
        if (e.type == EVENT_THEME) shown = 0;
    }
}
