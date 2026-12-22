/* clock [-b]: the time and date in a small window at the top right.
   With -b it opens behind the other windows, as the desktop does when it
   starts. */
#include "gui.h"
#include "canvas.h"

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
            canvas_fill(&c, 0, 0, W, H, RGB(15, 23, 42));
            strftime(text, sizeof(text), "%H:%M:%S", &t);
            canvas_text(&c, (W - canvas_text_width(text, 3)) / 2, 6, text, RGB(255, 255, 255), 3);
            strftime(text, sizeof(text), "%Y-%m-%d", &t);
            canvas_text(&c, (W - canvas_text_width(text, 1)) / 2, 60, text, RGB(148, 163, 184), 1);
            window_update(window, 0, 0, W, H);
        }
        /* Until the next second starts, or something happens. */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        struct window_event e;
        if (window_event(window, &e, 1000 - (uint64_t)ts.tv_nsec / 1000000) == 1 && e.type == EVENT_CLOSE) return 0;
    }
}
