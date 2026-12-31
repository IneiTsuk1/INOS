#include "desktop.h"
#include "session.h"

#define FRAME_US 16667              /* at most 60 frames a second, evenly spaced */
#define QUIT_US  1500000            /* how long programs get to close their windows */

static int display = -1;
static int64_t quit_at;             /* when to end whatever happens; 0: go on */
static volatile sig_atomic_t told_to_end;
static int exit_code = SESSION_DONE;
bool login_screen;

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

bool quitting(void) {
    return quit_at != 0;
}

void desktop_quit(int code) {
    if (quit_at) return;
    exit_code = code;
    quit_at = now_us() + QUIT_US;
    for (struct window *w = bottom; w; w = w->next) send_close(w);
}

/* The session manager does it (session.h). 0 or an errno value. */
int desktop_sleep(void) {
    if (quit_at) return EBUSY;
    return write(SESSION_SLEEP_FD, "", 1) == 1 || errno == EAGAIN ? 0 : errno;
}

void settings_reload(void) {
    uint32_t glass = theme()->panel;
    theme_reload();
    animate_setting();
    /* The picture takes a while: only if it is another one. */
    if (wallpaper_setting_changed() || theme()->panel != glass) background_changed();
    compose_restart();                          /* everything has other colours */
    for (struct window *w = bottom; w; w = w->next) {
        if (w->version >= 3) send_event(w, (struct window_event){ .type = EVENT_THEME });
    }
    tell_theme();
}

static void read_input(void) {
    struct input_event events[16];
    ssize_t n;
    while ((n = read(display, events, sizeof(events))) > 0) {
        int count = (int)((size_t)n / sizeof(events[0]));
        for (int i = 0; i < count; i++) {
            if (events[i].type == INPUT_SCREEN) compose_restart();
            else handle_input(&events[i]);
            if (events[i].type == INPUT_MOUSE) display_cursor(display, events[i].x, events[i].y, true);
        }
    }
}

/* desktop -s login|user|restarted: only the session manager (session.c)
   starts it. It lends us the display as descriptor 3, and as 4 the channel
   that programs connect to, and as 5 a pipe to ask for sleep. "login" shows only the login screen's window;
   "restarted" says that the desktop before us crashed. */
int main(int argc, char **argv) {
    struct display_info info;
    const char *kind = argc == 3 && strcmp(argv[1], "-s") == 0 ? argv[2] : "";
    display = 3;
    if (*kind == '\0' || display_info(display, &info) < 0) {
        fprintf(stderr, "desktop: the session manager starts this (service start session)\n");
        return 1;
    }
    login_screen = strcmp(kind, "login") == 0;
    pid_t session = getppid();
    fcntl(display, F_SETFD, FD_CLOEXEC);        /* not for the programs we start */
    fcntl(display, F_SETFL, O_NONBLOCK);
    fcntl(SESSION_SLEEP_FD, F_SETFD, FD_CLOEXEC);
    signal(SIGTERM, on_term);
    signal(SIGCHLD, on_child);
    signal(SIGPIPE, SIG_IGN);
    animate_setting();
    if (!compose_start(display, &info) || !clients_start(4)) {
        fprintf(stderr, "desktop: cannot start: %s\n", strerror(errno));
        return 1;
    }
    display_cursor(display, info.mouse_x, info.mouse_y, true);
    if (!login_screen) shell_start(strcmp(kind, "restarted") == 0);

    int64_t next_frame = 0;
    for (;;) {
        shell_tick();
        if (told_to_end || getppid() != session) desktop_quit(SESSION_DONE);
        int64_t now = now_us();
        if (quit_at && (bottom == NULL || now >= quit_at)) break;
        /* A signal just before poll does not end it: so look again every
           second whatever happens. */
        int wait = quit_at ? 50 : 1000;
        if (wallpaper_is_old()) background_changed();
        if (have_damage() || frames_wanted() || animating()) {
            if (now >= next_frame) {
                animate(now);
                if (have_damage()) compose_all();
                send_frames(now);
                /* The next turn after this one: a late frame does not
                   move those that follow. */
                next_frame += FRAME_US * ((now - next_frame) / FRAME_US + 1);
                now = now_us();
            }
            /* Nobody wakes us for the next step of something that moves. */
            if (have_damage() || frames_wanted() || animating()) {
                wait = next_frame > now ? (int)((next_frame - now) / 1000) + 1 : 0;
            }
        }
        else send_frames(now);                  /* to the hidden ones */
        tell_panels();
        if (!clients_have_room() && wait > 50) wait = 50;
        struct pollfd fds[2 + MAX_CLIENTS];
        fds[0] = (struct pollfd){ .fd = display, .events = POLLIN };
        int count = clients_poll(fds + 1);
        if (poll(fds, (nfds_t)count + 1, wait) <= 0) continue;
        if (fds[0].revents) read_input();
        clients_handle(fds + 1, count);
    }
    return exit_code;
}
