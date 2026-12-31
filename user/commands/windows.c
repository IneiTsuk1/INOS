/* windows: list the desktop's windows, or manage one by its number or its
   title. It asks the display server, which only listens to root for this. */
#include "libc.h"
#include "display_protocol.h"

static const char usage[] =
    "Usage: windows                                  list them, the top one last\n"
    "       windows minimise|maximise|left|right|restore|raise WINDOW\n"
    "       windows workspace NUMBER [WINDOW]        show it, or move a window there\n"
    "       windows move WINDOW X Y\n"
    "       windows resize WINDOW WIDTH HEIGHT\n"
    "       windows panels                           where the bar, the dock and the other panels are\n"
    "       windows stats                            the display server's frames\n"
    "       windows bench                            how fast the CPU and the graphics card draw\n";

static int server;

/* Send a request and read the answers up to DISPLAY_DONE. Each window goes
   to `each`. The error the server gave, or 0. */
static int ask(const struct display_message *request, void (*each)(const struct display_message *)) {
    struct display_message m;
    if (channel_send(server, request, sizeof(*request), -1) < 0) return errno;
    for (;;) {
        ssize_t n = channel_receive(server, &m, sizeof(m), NULL);
        if (n < 0 && errno == EINTR) continue;
        if (n != sizeof(m)) return EPIPE;       /* the desktop ended */
        if (m.type == DISPLAY_DONE) return m.error;
        if (m.type == DISPLAY_LINE) puts(m.text);
        else if (each) each(&m);
    }
}

static void print_window(const struct display_message *m) {
    char where[24] = "";
    if (m->key > 0) snprintf(where, sizeof(where), ", workspace %d", m->key + 1);
    printf("  %d  %s: at %d,%d, %d x %d pixels%s%s%s%s%s\n", m->id, m->text, m->x, m->y, m->width, m->height,
           m->flags & WINDOW_RESIZABLE ? ", resizable" : "", m->flags & DISPLAY_MINIMISED ? ", minimised" : "",
           m->flags & DISPLAY_MAXIMISED ? ", maximised" : "", where,
           m->flags & DISPLAY_FOCUSED ? " (focus)" : "");
}

static const char *wanted;
static int found;

static void match_title(const struct display_message *m) {
    if (strcmp(m->text, wanted) == 0) found = m->id;
}

static bool number(const char *text, int *out) {
    char *end;
    long value = strtol(text, &end, 10);
    *out = (int)value;
    return *text && *end == '\0' && value > -100000 && value < 100000;
}

int main(int argc, char **argv) {
    struct display_message m = { 0 };
    int a = 0, b = 0;
    const char *what = argc > 1 ? argv[1] : "", *title = argc > 2 ? argv[2] : NULL;
    bool one = argc == 3, two = argc == 5 && number(argv[3], &a) && number(argv[4], &b);
    if (argc == 1) m.type = DISPLAY_LIST;
    else if (argc == 2 && strcmp(what, "stats") == 0) m.type = DISPLAY_STATS;
    else if (argc == 2 && strcmp(what, "bench") == 0) m = (struct display_message){ .type = DISPLAY_STATS, .key = 1 };
    else if (argc == 2 && strcmp(what, "panels") == 0) m.type = DISPLAY_PANELS;
    else if (one && strcmp(what, "minimise") == 0) m.type = DISPLAY_MINIMISE;
    else if (one && strcmp(what, "maximise") == 0) m = (struct display_message){ .type = DISPLAY_PLACE, .key = 1 };
    else if (one && strcmp(what, "left") == 0) m = (struct display_message){ .type = DISPLAY_PLACE, .key = 2 };
    else if (one && strcmp(what, "right") == 0) m = (struct display_message){ .type = DISPLAY_PLACE, .key = 3 };
    else if ((one || argc == 4) && strcmp(what, "workspace") == 0 && number(argv[2], &a)) {
        m = (struct display_message){ .type = DISPLAY_WORKSPACE, .key = a - 1 };
        title = argc == 4 ? argv[3] : NULL;
        a = 0;
    }
    else if (one && strcmp(what, "restore") == 0) m.type = DISPLAY_RESTORE;
    else if (one && strcmp(what, "raise") == 0) m.type = DISPLAY_RAISE;
    else if (two && strcmp(what, "move") == 0) m.type = DISPLAY_MOVE;
    else if (two && strcmp(what, "resize") == 0) m.type = DISPLAY_ASK_RESIZE;
    else {
        fputs(usage, stderr);
        return 2;
    }
    server = channel_connect_wait(DISPLAY_CHANNEL);
    if (server < 0) {
        fputs("windows: the desktop is not running (type desktop to start it)\n", stderr);
        return 1;
    }
    if (title) {
        if (!number(title, &m.id)) {          /* a title: which number is that? */
            struct display_message list = { .type = DISPLAY_LIST };
            wanted = title;
            ask(&list, match_title);
            m.id = found ? found : -1;
        }
        m.x = m.width = a;
        m.y = m.height = b;
    }
    int error = ask(&m, print_window);
    if (error == ENOENT) fprintf(stderr, "windows: no window %s\n", title);
    else if (error == ENOTSUP) fprintf(stderr, "windows: window %s cannot be resized\n", title);
    else if (error) fprintf(stderr, "windows: %s\n", strerror(error));
    return error ? 1 : 0;
}
