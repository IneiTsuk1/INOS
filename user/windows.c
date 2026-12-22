/* windows: list the desktop's windows, or manage one by its number or its
   title. It asks the display server, which only listens to root for this. */
#include "libc.h"
#include "display_protocol.h"

static const char usage[] =
    "Usage: windows                                  list them, the top one last\n"
    "       windows minimise|restore|raise WINDOW\n"
    "       windows move WINDOW X Y\n"
    "       windows resize WINDOW WIDTH HEIGHT\n"
    "       windows stats                            the display server's frames\n";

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
    printf("  %d  %s: at %d,%d, %d x %d pixels%s%s%s\n", m->id, m->text, m->x, m->y, m->width, m->height,
           m->flags & WINDOW_RESIZABLE ? ", resizable" : "", m->flags & DISPLAY_MINIMISED ? ", minimised" : "",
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
    const char *what = argc > 1 ? argv[1] : "";
    bool one = argc == 3, two = argc == 5 && number(argv[3], &a) && number(argv[4], &b);
    if (argc == 1) m.type = DISPLAY_LIST;
    else if (argc == 2 && strcmp(what, "stats") == 0) m.type = DISPLAY_STATS;
    else if (one && strcmp(what, "minimise") == 0) m.type = DISPLAY_MINIMISE;
    else if (one && strcmp(what, "restore") == 0) m.type = DISPLAY_RESTORE;
    else if (one && strcmp(what, "raise") == 0) m.type = DISPLAY_RAISE;
    else if (two && strcmp(what, "move") == 0) m.type = DISPLAY_MOVE;
    else if (two && strcmp(what, "resize") == 0) m.type = DISPLAY_ASK_RESIZE;
    else {
        fputs(usage, stderr);
        return 2;
    }
    server = channel_connect(DISPLAY_CHANNEL);
    if (server < 0) {
        fputs("windows: the desktop is not running (type desktop to start it)\n", stderr);
        return 1;
    }
    if (argc > 2) {
        if (!number(argv[2], &m.id)) {          /* a title: which number is that? */
            struct display_message list = { .type = DISPLAY_LIST };
            wanted = argv[2];
            ask(&list, match_title);
            m.id = found;
        }
        m.x = m.width = a;
        m.y = m.height = b;
    }
    int error = ask(&m, print_window);
    if (error == ENOENT) fprintf(stderr, "windows: no window %s\n", argv[2]);
    else if (error == ENOTSUP) fprintf(stderr, "windows: window %s cannot be resized\n", argv[2]);
    else if (error) fprintf(stderr, "windows: %s\n", strerror(error));
    return error ? 1 : 0;
}
