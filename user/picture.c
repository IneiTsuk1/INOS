/* picture [-b X Y] FILE: show a .bmp picture in a window. With -b it opens
   behind the other windows with its corner at X, Y. (view, in the kernel's
   shell, shows one on the whole screen.) */
#include "gui.h"
#include "canvas.h"
#include "theme.h"

#define EDGE 16                     /* around the picture */
#define MAX_W 1000                  /* a bigger one is shown smaller */
#define MAX_H 600

int main(int argc, char **argv) {
    int x = -1, y = -1, flags = 0, at = 1;
    if (argc == 5 && strcmp(argv[1], "-b") == 0) {
        x = atoi(argv[2]);
        y = atoi(argv[3]);
        flags = WINDOW_BEHIND;
        at = 4;
    }
    if (at + 1 != argc) {
        print_error("Usage: picture [-b X Y] FILE\n");
        return 2;
    }
    struct canvas picture;
    const char *problem = bmp_load(argv[at], &picture);
    if (problem) {
        fprintf(stderr, "picture: %s: %s\n", argv[at], problem);
        return 1;
    }
    int w = picture.width, h = picture.height;
    if (w > MAX_W) { h = (int)((int64_t)h * MAX_W / w); w = MAX_W; }
    if (h > MAX_H) { w = (int)((int64_t)w * MAX_H / h); h = MAX_H; }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    int window = window_create_at(x, y, w + 2 * EDGE, h + 2 * EDGE, "Picture", flags);
    uint32_t *pixels = window < 0 ? NULL : window_map(window, w + 2 * EDGE, h + 2 * EDGE);
    if (pixels == NULL) {
        print_error("picture: no desktop (type desktop first)\n");
        return 1;
    }
    struct canvas c = { pixels, w + 2 * EDGE, h + 2 * EDGE, w + 2 * EDGE };
    struct window_event e = { .type = EVENT_THEME };
    while (e.type != EVENT_CLOSE) {
        if (e.type == EVENT_THEME) {
            canvas_fill(&c, 0, 0, c.width, c.height, theme()->face);
            canvas_image(&c, EDGE, EDGE, w, h, &picture);
            window_update(window, 0, 0, c.width, c.height);
        }
        e.type = 0;
        if (window_event(window, &e, 60000) < 0) return 1;
    }
    return 0;
}
