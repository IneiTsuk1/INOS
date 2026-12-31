/* displaytest: checks what a display server in user space is built on
   (docs/gui.md): channels, and the display.

     displaytest          a line per check, and "displaytest: ok" if all
                          passed. Not while the desktop runs: it has the screen
     displaytest serve N  a very small display server for up to N seconds, and
                          a client in a process of its own. The client draws
                          in shared memory and sends it over a channel; the
                          server puts it on the screen, moves the pointer, and
                          sends the client its clicks. It prints every key and
                          turn of the wheel, and Escape ends it */
#include "libc.h"
#include "gui.h"
#include "fcntl.h"
#include "poll.h"
#include "sys/mman.h"
#include "sys/wait.h"

#define NAME "/displaytest"
#define W 200
#define H 120
#define AT_X 300                    /* where the server puts the client's picture */
#define AT_Y 200
#define DESK  RGB(15, 23, 42)
#define BLUE  RGB(37, 99, 235)
#define GREEN RGB(22, 163, 74)

static int failures;

static void check(const char *what, bool ok) {
    printf("displaytest: %s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok) failures++;
}

/* Shared memory with no name left: only who we send it to can map it. */
static uint32_t *shared_picture(int *fd) {
    char name[32];
    snprintf(name, sizeof(name), "/displaytest-%d", getpid());
    *fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (*fd < 0) return NULL;
    shm_unlink(name);
    if (ftruncate(*fd, W * H * 4) < 0) return NULL;
    void *p = mmap(NULL, W * H * 4, PROT_READ | PROT_WRITE, MAP_SHARED, *fd, 0);
    return p == MAP_FAILED ? NULL : p;
}

static void fill_all(uint32_t *pixels, int count, uint32_t colour) {
    for (int i = 0; i < count; i++) pixels[i] = colour;
}

static bool ready(int fd, int events, int ms) {
    struct pollfd p = { .fd = fd, .events = (short)events };
    return poll(&p, 1, ms) == 1 && (p.revents & events);
}

/* ---- Drawing by the graphics card ------------------------------------------------ */

/* Does display_draw refuse this one, with that error? */
static bool refused(int display, struct display_draw d, int error) {
    return display_draw(display, &d, 1) == -1 && errno == error;
}

/* "": all is well. Without a card that can draw, only that it says so. */
static const char *drawing(int display, const struct display_info *info) {
    int w = (int)info->width, h = (int)info->height;
    struct display_draw forget = { .what = DRAW_FORGET };
    static struct display_draw many[DISPLAY_DRAW_MAX];
    if (display_draw(display, &forget, 0) != -1 || errno != EINVAL) return "no commands";
    if (display_draw(display, &forget, DISPLAY_DRAW_MAX + 1) != -1 || errno != EINVAL) return "too many commands";
    if (display_draw(display, (const struct display_draw *)8, 1) != -1 || errno != EFAULT) return "commands that are not there";
    if (display_draw(0, &forget, 1) != -1 || errno != EBADF) return "another descriptor";
    if (display_draw(display, &forget, 1) < 0) return errno == ENOTSUP ? "" : "the answer without a card";
    struct display_draw new = { .what = DRAW_NEW, .picture = 1, .x = 0, .y = 0, .width = 64, .height = 32 };
    if (display_draw(display, &new, 1) < 0) return "a new picture";
    const struct display_draw wrong[] = {
        { .what = 0 }, { .what = DRAW_SHOW + 1 }, new,      /* that number is taken */
        { .what = DRAW_NEW, .picture = 0, .x = 0, .y = 0, .width = 8, .height = 8 },
        { .what = DRAW_NEW, .picture = DRAW_PICTURES + 1, .x = 0, .y = 0, .width = 8, .height = 8 },
        { .what = DRAW_NEW, .picture = 2, .x = 0, .y = 0, .width = 0, .height = 8 },
        { .what = DRAW_NEW, .picture = 2, .x = 0, .y = 0, .width = 1 << 30, .height = 1 << 30 },
        { .what = DRAW_FREE, .picture = 2 },
        { .what = DRAW_UPLOAD, .picture = 2, .x = 0, .y = 0, .width = 8, .height = 8, .pitch = 8 },
        { .what = DRAW_UPLOAD, .picture = 1, .x = 60, .y = 0, .width = 8, .height = 8, .pitch = 8 },
        { .what = DRAW_UPLOAD, .picture = 1, .x = 0, .y = -1, .width = 8, .height = 8, .pitch = 8 },
        { .what = DRAW_UPLOAD, .picture = 1, .x = 0, .y = 0, .width = 8, .height = 8, .pitch = 7 },
        { .what = DRAW_UPLOAD, .picture = 1, .x = 0, .y = 0, .width = 8, .height = 8, .pitch = 0xFFFFFFFF },
        { .what = DRAW_UPLOAD, .picture = 1, .x = 0, .y = 0, .width = 8, .height = 8, .pitch = 8, .from = (uint32_t)(w * h - 63) },
        { .what = DRAW_UPLOAD, .picture = 1, .x = 0, .y = 0, .width = 8, .height = 8, .pitch = 8, .from = 0xFFFFFFFF },
        { .what = DRAW_PICTURE, .picture = 1, .x = w - 7, .y = 0, .width = 8, .height = 8 },
        { .what = DRAW_PICTURE, .picture = 1, .x = 0, .y = 0, .width = 8, .height = 8, .from_x = 57 },
        { .what = DRAW_PICTURE, .picture = 1, .x = 0, .y = 0, .width = 8, .height = 8, .from_y = -1 },
        { .what = DRAW_PICTURE, .picture = 1, .x = 0, .y = 0, .width = 8, .height = 8, .from_y = 0x7FFFFFFF },
        { .what = DRAW_FILL, .x = 0, .y = 0, .width = w, .height = h + 1 },
        { .what = DRAW_KEEP, .x = -1, .y = 0, .width = 8, .height = 8 },
        { .what = DRAW_BACK, .x = 0, .y = 0, .width = 8, .height = 0 },
        { .what = DRAW_SHOW, .x = 0x7FFFFFFF, .y = 0, .width = 8, .height = 8 },
        { .what = DRAW_GLASS, .x = w, .y = 0, .width = 40, .height = 40 },
        { .what = DRAW_GLASS, .x = 0, .y = 0, .width = w + 1, .height = 40 },
        { .what = DRAW_GLASS, .x = 0, .y = 0, .width = 40, .height = 40, .radius = 21 },
        { .what = DRAW_GLASS, .x = 0, .y = 0, .width = 40, .height = 40, .radius = 0xFFFFFFFF },
    };
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        static char text[40];
        snprintf(text, sizeof(text), "wrong command %zu", i);
        if (!refused(display, wrong[i], EINVAL)) return text;
    }
    /* Pictures have a limit in all, and room comes back. */
    int made = 0;
    for (; made < 8; made++) {
        many[made] = (struct display_draw){ .what = DRAW_NEW, .picture = (uint32_t)made + 2, .x = 0, .y = 0, .width = 4096, .height = 4096 };
        if (display_draw(display, &many[made], 1) < 0) break;
    }
    if (made == 0 || made == 8 || errno != ENOMEM) return "the limit for all pictures";
    if (display_draw(display, &forget, 1) < 0 || display_draw(display, &many[0], 1) < 0) return "room after DRAW_FORGET";
    /* A full list, with glass that hangs over the edge, and pictures from the end of the memory. */
    many[0] = forget;
    many[1] = new;
    many[2] = (struct display_draw){ .what = DRAW_UPLOAD, .picture = 1, .x = 56, .y = 24, .width = 8, .height = 8, .pitch = 8,
                                     .from = (uint32_t)(w * h - 64) };
    for (int i = 3; i < DISPLAY_DRAW_MAX - 1; i++) {
        many[i] = i % 8 ? (struct display_draw){ .what = DRAW_PICTURE, .picture = 1, .x = i, .y = i, .width = 64, .height = 32,
                                                  .colour = 0x80000000 }
                        : (struct display_draw){ .what = DRAW_GLASS, .x = i % 16 ? -20 : w - 20, .y = h - 20, .width = 40,
                                                  .height = 40, .colour = 0x80FFFFFF, .radius = 20 };
    }
    many[DISPLAY_DRAW_MAX - 1] = (struct display_draw){ .what = DRAW_SHOW, .x = 0, .y = 0, .width = w, .height = h };
    for (int i = 0; i < 20; i++) if (display_draw(display, many, DISPLAY_DRAW_MAX) < 0) return "a full list";
    return display_draw(display, &forget, 1) < 0 ? "forgetting it" : "";
}

/* ---- The checks --------------------------------------------------------------- */

static void check_channels(void) {
    char text[64];
    int fd = 0, code = -1;
    check("connecting to a name nobody has is refused", channel_connect(NAME) == -1 && errno == ECONNREFUSED);
    check("a name must start with /", channel_listen("displaytest") == -1 && errno == EINVAL);
    int listener = channel_listen(NAME);
    check("listen on a name", listener >= 0);
    check("a name has one listener", channel_listen(NAME) == -1 && errno == EADDRINUSE);
    check("nobody to accept yet", !ready(listener, POLLIN, 0));

    int child = fork();
    if (child == 0) {
        /* The client: send a picture, change it when told, and go. */
        int server = channel_connect(NAME), picture;
        uint32_t *pixels = shared_picture(&picture);
        if (server < 0 || pixels == NULL) exit(1);
        fill_all(pixels, W * H, BLUE);
        if (channel_send(server, "hello", 5, picture) != 5) exit(2);
        if (channel_send(server, "second", 6, -1) != 6) exit(3);
        if (channel_receive(server, text, sizeof(text), NULL) != 2) exit(4);
        fill_all(pixels, W * H, GREEN);
        if (channel_send(server, "drawn", 5, -1) != 5) exit(5);
        exit(0);
    }
    check("poll says a client is waiting", ready(listener, POLLIN, 5000));
    int client = channel_accept(listener);
    check("accept it", client >= 0);
    struct channel_peer peer = { .uid = 9, .gid = 9 };
    check("the kernel says who it is", channel_peer(client, &peer) == 0 && peer.pid == child && peer.uid == 0);
    check("poll says a message is there", ready(client, POLLIN, 5000));
    check("a buffer too small: EMSGSIZE, and the message stays",
          channel_receive(client, text, 2, &fd) == -1 && errno == EMSGSIZE);
    check("a message arrives whole", channel_receive(client, text, sizeof(text), &fd) == 5 && memcmp(text, "hello", 5) == 0);
    check("and brings its open file", fd >= 0);
    uint32_t *pixels = mmap(NULL, W * H * 4, PROT_READ, MAP_SHARED, fd, 0);
    check("which we can map", pixels != MAP_FAILED);
    if (pixels == MAP_FAILED) exit(1);
    check("and see the client's pixels in", pixels[0] == BLUE && pixels[W * H - 1] == BLUE);
    check("messages do not run together, and carry no file unless one was sent",
          channel_receive(client, text, sizeof(text), &fd) == 6 && fd == -1);
    channel_send(client, "go", 2, -1);
    check("the client draws again, and we see it with nothing copied",
          channel_receive(client, text, sizeof(text), NULL) == 5 && pixels[W * H / 2] == GREEN);
    check("then its end is closed", channel_receive(client, text, sizeof(text), NULL) == 0);
    check("sending to it gives EPIPE", channel_send(client, "x", 1, -1) == -1 && errno == EPIPE);
    wait_code(child, &code);
    check("the client saw no error", code == 0);
    munmap(pixels, W * H * 4);
    close(client);

    /* Both ends here: limits, and what may not be sent. */
    int a = channel_connect(NAME), b = channel_accept(listener), sent = 0;
    fcntl(a, F_SETFL, O_NONBLOCK);
    while (sent < 1000 && channel_send(a, "x", 1, -1) == 1) sent++;
    check("a full channel says EAGAIN", sent > 0 && sent < 1000 && errno == EAGAIN);
    check("and poll says it has no room", !ready(a, POLLOUT, 0));
    channel_receive(b, text, sizeof(text), NULL);
    check("until a message is read", ready(a, POLLOUT, 0));
    check("a channel cannot carry a channel", channel_send(b, "x", 1, a) == -1 && errno == EINVAL);
    check("read is not for channels", read(b, text, 1) == -1 && errno == EINVAL);
    close(a);
    close(b);

    /* A file in a message nobody read must be let go too. */
    struct vm_stats before, after;
    vmstat(&before);
    for (int i = 0; i < 20; i++) {
        int picture;
        uint32_t *p = shared_picture(&picture);
        a = channel_connect(NAME);
        if (p == NULL || a < 0) break;
        fill_all(p, W * H, BLUE);
        channel_send(a, "lost", 4, picture);
        close(channel_accept(listener));
        close(a);
        close(picture);
        munmap(p, W * H * 4);
    }
    vmstat(&after);
    check("files in unread messages are freed", after.free_pages + 100 > before.free_pages);
    close(listener);
    check("a closed name is free again", channel_connect(NAME) == -1 && errno == ECONNREFUSED);
}

static void check_display(void) {
    struct display_info info, other;
    int code = -1, child = fork();
    if (child == 0) {
        if (setuid(65534) < 0) exit(1);
        exit(display_open(&other) == -1 && errno == EPERM ? 0 : 2);
    }
    wait_code(child, &code);
    check("only root may take the display", code == 0);
    int display = display_open(&info);
    check("take the display", display >= 0);
    if (display < 0) return;
    int again = display_open(&other), error = errno;
    uint32_t *pixels = display_map(display, &info);
    bool drawn = false, fast = false;
    uint64_t us = 0;
    if (pixels) {
        struct timespec from, to;
        fill_all(pixels, (int)(info.width * info.height), DESK);
        clock_gettime(CLOCK_MONOTONIC, &from);
        for (int i = 0; i < 10; i++) drawn = display_present(display, 0, 0, (int)info.width, (int)info.height) == 0;
        clock_gettime(CLOCK_MONOTONIC, &to);
        us = (uint64_t)((to.tv_sec - from.tv_sec) * 1000000 + (to.tv_nsec - from.tv_nsec) / 1000) / 10;
        fast = us < 100000;
    }
    /* Several parts at once: some of them are not on the screen, one is empty. */
    struct display_rect parts[DISPLAY_SHOW_MAX + 1] = { { 0, 0, 40, 40 }, { -30, -30, 50, 50 }, { 100000, 7, 9, 9 },
        { 5, 5, 0, 0 }, { (int)info.width - 10, (int)info.height - 10, 1 << 30, 1 << 30 } };
    for (int i = 5; i < DISPLAY_SHOW_MAX; i++) parts[i] = (struct display_rect){ i * 8, i * 4, 8, 4 };
    bool several = display_show(display, parts, 5) == 0 && display_show(display, parts, DISPLAY_SHOW_MAX) == 0;
    bool limits = display_show(display, parts, 0) == -1 && errno == EINVAL &&
                  display_show(display, parts, DISPLAY_SHOW_MAX + 1) == -1 && errno == EINVAL &&
                  display_show(display, (const struct display_rect *)8, 1) == -1 && errno == EFAULT &&
                  display_show(0, parts, 1) == -1 && errno == EBADF;
    const char *wrong = drawing(display, &info);
    /* The pointer moves faster than any card can follow, and nothing is lost. */
    bool moves = true;
    for (int i = 0; i < 200; i++) moves = display_cursor(display, i, i, i % 50 != 0) == 0 && moves;
    bool cut = display_present(display, -50, 100000, 1 << 30, 1 << 30) == 0;
    bool pointer = display_cursor(display, -5, 3, true) == 0;
    struct input_event e;
    fcntl(display, F_SETFL, O_NONBLOCK);
    while (read(display, &e, sizeof(e)) > 0) { }
    bool no_input = errno == EAGAIN;
    bool small = read(display, &e, sizeof(e) - 1) == -1 && errno == EINVAL;
    munmap(pixels, (size_t)info.pitch * info.height);
    close(display);                             /* only now can what we print be seen */
    check("nobody else can take it meanwhile", again == -1 && error == EBUSY);
    check("map its picture", pixels != NULL);
    check(*wrong ? wrong : "have the graphics card draw, or be told that none can", *wrong == '\0');
    check("show it", drawn && fast);
    printf("displaytest: %u x %u pixels, a whole screen shown in %lu us\n", info.width, info.height, us);
    check("a rectangle off the screen is cut", cut && pointer);
    check("show many parts at once", several);
    check("but not none, too many, or from memory that is not ours", limits);
    check("move the pointer 200 times", moves);
    check("no input waiting gives EAGAIN, half an event EINVAL", no_input && small);
    display = display_open(&info);
    check("closing it gives it back", display >= 0);
    close(display);
}

/* ---- The small display server --------------------------------------------------- */

/* The client's side: it never touches the screen. */
static void run_client(void) {
    int server = channel_connect(NAME), picture;
    uint32_t *pixels = shared_picture(&picture);
    char message[16];
    if (server < 0 || pixels == NULL) exit(1);
    fill_all(pixels, W * H, BLUE);
    channel_send(server, "show", 4, picture);
    while (channel_receive(server, message, sizeof(message), NULL) > 0) {      /* a click */
        fill_all(pixels, W * H, GREEN);
        channel_send(server, "changed", 7, -1);
    }
    exit(0);
}

static int serve(int seconds) {
    struct display_info info;
    int display = display_open(&info);
    if (display < 0) {
        printf("displaytest: cannot take the display: %s\n", strerror(errno));
        return 1;
    }
    uint32_t *screen = display_map(display, &info), *picture = NULL;
    int listener = channel_listen(NAME);
    if (screen == NULL || listener < 0) return 1;
    int child = fork();
    if (child == 0) {
        close(display);
        close(listener);
        run_client();
    }
    int width = (int)info.width, client = channel_accept(listener);
    fill_all(screen, width * (int)info.height, DESK);
    display_present(display, 0, 0, width, (int)info.height);
    display_cursor(display, info.mouse_x, info.mouse_y, true);
    printf("displaytest: serving\n");

    uint32_t buttons = 0;
    uint64_t end = uptime() + (uint64_t)seconds * 1000;
    bool done = client < 0;
    while (!done && uptime() < end) {
        struct pollfd fds[2] = { { .fd = display, .events = POLLIN }, { .fd = client, .events = POLLIN } };
        if (poll(fds, 2, 200) <= 0) continue;
        if (fds[1].revents) {
            char message[16];
            int fd = -1;
            if (channel_receive(client, message, sizeof(message), &fd) <= 0) break;
            if (fd >= 0) {
                picture = mmap(NULL, W * H * 4, PROT_READ, MAP_SHARED, fd, 0);
                close(fd);
                if (picture == MAP_FAILED) break;
            }
            for (int y = 0; picture && y < H; y++) {
                memcpy(screen + (AT_Y + y) * width + AT_X, picture + y * W, W * 4);
            }
            display_present(display, AT_X, AT_Y, W, H);
        }
        struct input_event events[8];
        ssize_t n = fds[0].revents ? read(display, events, sizeof(events)) : 0;
        for (int i = 0; i < (int)(n / (ssize_t)sizeof(events[0])); i++) {
            struct input_event *e = &events[i];
            if (e->type == INPUT_KEY) {
                printf("displaytest: key 0x%x state %u modifiers %u types %d\n", e->code, e->state,
                       e->modifiers, e->key);
                if (e->key == 27) done = true;
                continue;
            }
            display_cursor(display, e->x, e->y, true);
            if (e->wheel) printf("displaytest: wheel %d\n", e->wheel);
            bool pressed = (e->buttons & MOUSE_LEFT) && !(buttons & MOUSE_LEFT);
            buttons = e->buttons;
            if (pressed && e->x >= AT_X && e->x < AT_X + W && e->y >= AT_Y && e->y < AT_Y + H) {
                channel_send(client, "click", 5, -1);
            }
        }
    }
    close(client);                              /* the client ends when it sees this */
    close(display);
    int code = -1;
    wait_code(child, &code);
    printf("displaytest: served\n");
    return code;
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "serve") == 0) return serve(atoi(argv[2]));
    check_channels();
    check_display();
    printf("displaytest: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
