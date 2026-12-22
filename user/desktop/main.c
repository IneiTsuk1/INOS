#include "desktop.h"

#define FRAME_US 10000              /* at most 100 frames a second */
#define QUIT_US  1500000            /* how long programs get to close their windows */

static int display = -1;
static int64_t quit_at;             /* when to end whatever happens; 0: go on */
static volatile sig_atomic_t told_to_end;

static void on_term(int sig) {
    (void)sig;
    told_to_end = 1;
}

static void on_child(int sig) {     /* it only has to end poll: shell_tick collects the child */
    (void)sig;
}

int64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

void desktop_quit(void) {
    if (quit_at) return;
    quit_at = now_us() + QUIT_US;
    for (struct window *w = bottom; w; w = w->next) send_close(w);
}

static void read_input(void) {
    struct input_event events[16];
    ssize_t n;
    while ((n = read(display, events, sizeof(events))) > 0) {
        int count = (int)((size_t)n / sizeof(events[0]));
        for (int i = 0; i < count; i++) {
            handle_input(&events[i]);
            if (events[i].type == INPUT_MOUSE) display_cursor(display, events[i].x, events[i].y, true);
        }
    }
}

int main(int argc, char **argv) {
    struct display_info info;
    /* Programs must not wait for a server that has no screen: so first the
       display, and the channel's name last. */
    display = display_open(&info);
    if (display < 0) {
        fprintf(stderr, errno == EBUSY ? "desktop: something else has the screen (is a desktop running?)\n"
                                       : "desktop: cannot take the screen: %s\n", strerror(errno));
        return 1;
    }
    fcntl(display, F_SETFL, O_NONBLOCK);
    signal(SIGTERM, on_term);
    signal(SIGCHLD, on_child);
    signal(SIGPIPE, SIG_IGN);
    if (!compose_start(display, &info) || !clients_start()) {
        fprintf(stderr, "desktop: cannot start: %s\n", strerror(errno));
        return 1;
    }
    display_cursor(display, info.mouse_x, info.mouse_y, true);
    shell_start(argc > 1 && strcmp(argv[1], "terminal") == 0);

    int64_t next_frame = 0;
    for (;;) {
        int wait = shell_tick();
        if (told_to_end) desktop_quit();
        int64_t now = now_us();
        if (quit_at && (bottom == NULL || now >= quit_at)) break;
        /* A signal just before poll does not end it: so look again every
           second whatever happens. */
        int most = quit_at ? 50 : 1000;
        if (wait < 0 || wait > most) wait = most;
        if (have_damage()) {
            if (now >= next_frame) {
                compose_all();
                next_frame = now + FRAME_US;
            } else {
                wait = (int)((next_frame - now) / 1000) + 1;
            }
        }
        struct pollfd fds[2 + MAX_CLIENTS];
        fds[0] = (struct pollfd){ .fd = display, .events = POLLIN };
        int count = clients_poll(fds + 1);
        if (poll(fds, (nfds_t)count + 1, wait) <= 0) continue;
        if (fds[0].revents) read_input();
        clients_handle(fds + 1, count);
    }
    return 0;                       /* the kernel puts the text console back */
}
