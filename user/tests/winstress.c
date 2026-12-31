/* winstress [SECONDS [SEED]]: programs that keep the desktop as busy as they can, all
   at once: they open, resize, draw, copy and close, are killed in the middle, or
   send nonsense. Meanwhile we move their windows about, and measure how long the
   display server takes to answer. wintest checks what each message does; this
   checks that the desktop stays quick, gives everything back, and is still the
   same process in the end.

   It prints a line for each check, and the seed, which gives the same choices
   again (not the same timing). Exit code 0: all is well. Run it as root, while the
   desktop runs. */
#include "libc.h"
#include "display_protocol.h"
#include "gui.h"
#include "sys/mman.h"

#define PLAYERS   4                 /* programs that keep to the rules */
#define LIARS     2                 /* and that do not */
#define TITLE     "stress"
#define SLOW_MS   2000              /* an answer after this is no answer */
#define SETTLE_MS     10000         /* and so long the last windows may take to go */
#define LEAK_LIMIT_KB 8192          /* of its heap, which only grows: a screen (4 MiB), windows that fade out, letters */

static int failures;
static uint64_t state;

static uint64_t next(void) {                    /* xorshift64* */
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545F4914F6CDD1Dull;
}

static int below(int n) {
    return (int)(next() >> 33) % n;
}

static void check(const char *what, bool ok) {
    printf("winstress: %s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok) failures++;
}

/* ---- One that keeps to the rules ------------------------------------------------- */

struct own_window {
    int window, dialog;             /* 0: none */
    int width, height;
};

static bool open_one(struct own_window *w) {
    w->width = 1 + below(700);
    w->height = 1 + below(500);
    w->window = window_create_at(below(1200) - 100, below(800) - 50, w->width, w->height, TITLE,
                                 WINDOW_RESIZABLE | (below(4) == 0 ? WINDOW_BEHIND : 0));
    if (w->window < 0) w->window = 0;           /* too many are open */
    return w->window > 0;
}

static void draw_some(const struct own_window *w) {
    uint32_t *pixels = window_map(w->window, w->width, w->height);
    if (pixels == NULL) _exit(10);
    struct picture p = { pixels, w->width, w->height };
    int x = below(w->width), y = below(w->height), width = 1 + below(w->width - x), height = 1 + below(w->height - y);
    fill(&p, x, y, width, height, (uint32_t)next() & 0xFFFFFF);
    window_unmap(pixels, w->width, w->height);
    window_update(w->window, x, y, width, height);
}

/* Everything that waits, and what a program would do about it. */
static void take_events(struct own_window *w) {
    struct window_event e;
    while (window_event(w->window, &e, 0) == 1) {
        if (e.type == EVENT_CLOSE) _exit(0);    /* the desktop closed us */
        if (e.type == EVENT_RESIZE && window_resize(w->window, e.x, e.y) == 0) {
            w->width = e.x;
            w->height = e.y;
            window_update(w->window, 0, 0, e.x, e.y);
        }
        if (e.type == EVENT_PASTE) free(clipboard_take(w->window, NULL));
    }
}

static void play(void) {
    struct own_window all[3] = { 0 };
    char text[200];
    for (;;) {
        struct own_window *w = &all[below(3)];
        if (w->window == 0) {
            if (!open_one(w)) usleep(20000);
            continue;
        }
        if (below(4)) take_events(w);           /* not always: some fall behind */
        switch (below(16)) {
        case 0:
            if (w->dialog) window_close(w->dialog);
            window_close(w->window);
            *w = (struct own_window){ 0 };
            break;
        case 1: {
            int width = 1 + below(900), height = 1 + below(600);
            if (window_resize(w->window, width, height) == 0) {
                w->width = width;
                w->height = height;
            }
            break;
        }
        case 2:
            window_title(w->window, below(2) ? TITLE : TITLE " with a much longer title than has room \xC3\xA9\xC3");
            break;
        case 3:
            window_icon(w->window, below(2) ? "terminal" : "nosuch");
            break;
        case 4:
            memset(text, 'a' + below(26), sizeof(text));
            clipboard_copy(w->window, text, 1 + (size_t)below(sizeof(text)));
            break;
        case 5: clipboard_ask(w->window); break;
        case 6: window_frame(w->window); break;
        case 7:
            if (w->dialog) {
                window_close(w->dialog);
                w->dialog = 0;
            } else {
                w->dialog = window_dialog(w->window, 10 + below(300), 10 + below(200), TITLE " dialog", 0);
                if (w->dialog < 0) w->dialog = 0;
            }
            break;
        case 8: drag_start(w->window, DRAG_TEXT, "nothing", 7, "nothing"); break;
        case 9: usleep((unsigned)below(20000)); break;
        case 10:
            if (below(40) == 0) _exit(0);       /* and leave it all as it is */
            break;
        default: draw_some(w);
        }
    }
}

/* ---- One that does not ---------------------------------------------------------------- */

static int any_number(void) {
    static const int odd[] = { 0, 1, -1, 2, 100, 4096, 4097, INT32_MAX, INT32_MIN, 0x10000, 65535 };
    switch (below(3)) {
    case 0: return odd[below(sizeof(odd) / sizeof(odd[0]))];
    case 1: return below(1000);
    default: return (int)next();
    }
}

static int any_file(size_t *bytes) {
    static int made;
    char name[32];
    *bytes = 4096u * (unsigned)below(300);
    if (below(4) == 0) return below(2) ? open("/etc/passwd", O_RDONLY) : open("/dev/zero", O_RDWR);
    snprintf(name, sizeof(name), "/winstress-%d-%d", (int)getpid(), made++);
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -1;
    shm_unlink(name);
    ftruncate(fd, (off_t)*bytes);
    if (below(8)) fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK);
    return fd;
}

/* As an app that gave something up: it may have windows, but whatever it asks about
   those of others must be refused. Exit code 1 if it got anything. */
static void lie(uint64_t end) {
    int server = -1;
    if (deny(DENY_SOUND, 0) < 0) _exit(3);
    while (uptime() < end) {
        struct display_message m, answer;
        if (server < 0) {
            server = channel_connect(DISPLAY_CHANNEL);
            if (server < 0) {
                usleep(1000);
                continue;
            }
            fcntl(server, F_SETFL, O_NONBLOCK);
        }
        for (size_t i = 0; i < sizeof(m) / 4; i++) ((uint32_t *)&m)[i] = (uint32_t)next();
        m.type = below(5) ? below(20) : below(3) ? 95 + below(30) : any_number();
        m.id = any_number();
        m.flags = below(8);
        m.x = any_number();
        m.y = any_number();
        m.width = any_number();
        m.height = any_number();
        m.key = any_number();
        m.version = below(6);
        size_t bytes = 0, length = below(200) ? sizeof(m) : 1 + (size_t)below(300);
        int fd = below(2) ? any_file(&bytes) : -1;
        if (m.type == DISPLAY_OPEN || below(30) == 0) {     /* now and then one that could be true */
            m.type = DISPLAY_OPEN;
            m.version = 1 + below(DISPLAY_VERSION);
            m.width = 1 + below(500);
            m.height = (int)(bytes / 4 / (size_t)m.width);
        }
        char data[300] = { 0 };
        memcpy(data, &m, sizeof(m));
        ssize_t n = channel_send(server, data, length, fd);
        bool gone = n < 0 && errno == EPIPE;
        if (fd >= 0) close(fd);
        for (;;) {
            fd = -1;
            n = channel_receive(server, &answer, sizeof(answer), &fd);
            if (fd >= 0) close(fd);
            if (n <= 0) break;
            if (answer.type == DISPLAY_WINDOW || answer.type == DISPLAY_LINE ||
                (answer.type == DISPLAY_DONE && answer.error != EPERM)) _exit(1);
        }
        if (n == 0) gone = true;                /* it had enough of us */
        if (gone || below(300) == 0) {
            close(server);
            server = -1;
        }
    }
    _exit(0);
}

/* ---- Us: the windows command, and more ---------------------------------------------------- */

static uint64_t slowest;
static int asked, unanswered;

/* One request. The windows of the answer go to `each`. The error, or -1: no answer. */
static int ask(struct display_message m, void (*each)(const struct display_message *)) {
    uint64_t from = uptime();
    int result = -1;
    asked++;
    int server = channel_connect_wait(DISPLAY_CHANNEL);
    if (server >= 0 && channel_send(server, &m, sizeof(m), -1) == sizeof(m)) {
        while (channel_receive(server, &m, sizeof(m), NULL) == sizeof(m)) {
            if (m.type == DISPLAY_DONE) {
                result = m.error;
                break;
            }
            if (each) each(&m);
        }
    }
    if (server >= 0) close(server);
    uint64_t took = uptime() - from;
    if (took > slowest) slowest = took;
    if (result < 0) unanswered++;
    return result;
}

static int window_count, ours[32], our_count;

static void count_window(const struct display_message *m) {
    if (m->type != DISPLAY_WINDOW) return;
    window_count++;
    if (strncmp(m->text, TITLE, strlen(TITLE)) == 0 && our_count < 32) ours[our_count++] = m->id;
}

static int list(void) {
    window_count = our_count = 0;
    return ask((struct display_message){ .type = DISPLAY_LIST }, count_window);
}

/* Wait until there are `count` windows again: those of programs that ended
   fade out first, which takes a slow machine a while. */
static bool settled(int count) {
    for (uint64_t end = uptime() + SETTLE_MS; uptime() < end; usleep(100000)) {
        if (list() == 0 && window_count == count) return true;
    }
    printf("winstress: %d windows, and %d before\n", window_count, count);
    return false;
}

static void meddle(void) {
    static const int what[] = { DISPLAY_MINIMISE, DISPLAY_RESTORE, DISPLAY_RAISE, DISPLAY_MOVE, DISPLAY_ASK_RESIZE,
                                DISPLAY_PLACE, DISPLAY_WORKSPACE };
    if (list() != 0 || our_count == 0) return;
    struct display_message m = { .type = what[below(sizeof(what) / sizeof(what[0]))], .id = ours[below(our_count)] };
    m.x = below(1400) - 200;
    m.y = below(900) - 100;
    m.width = below(1000);
    m.height = below(700);
    m.key = below(m.type == DISPLAY_PLACE ? 8 : 4);
    ask(m, NULL);                               /* that window may be gone by now: ENOENT */
    if (below(10) == 0) ask((struct display_message){ .type = DISPLAY_WORKSPACE, .key = below(4) }, NULL);
    if (below(10) == 0) ask((struct display_message){ .type = DISPLAY_STATS }, NULL);
    if (below(20) == 0) ask((struct display_message){ .type = DISPLAY_SETTINGS }, NULL);
}

/* The display server's process, and its memory in KiB: from /proc/tasks. */
static int process_named(const char *wanted, long *memory) {
    char line[200], name[64];
    int id, process, parent, user, found = -1;
    FILE *f = fopen("/proc/tasks", "r");
    while (f && fgets(line, sizeof(line), f)) {
        long kb;
        if (sscanf(line, "%d %d %d %d %*s %*d %*d %*u %ld %63s", &id, &process, &parent, &user, &kb, name) == 6 &&
            id == process && strcmp(name, wanted) == 0) {
            found = id;
            *memory = kb;
        }
    }
    if (f) fclose(f);
    return found;
}

/* A new window gets its picture on the screen. */
static bool still_draws(void) {
    struct window_event e;
    int window = window_create(200, 100, "after the stress", 0);
    bool shown = false;
    if (window < 0) return false;
    window_update(window, 0, 0, 200, 100);
    window_frame(window);
    for (uint64_t end = uptime() + SLOW_MS; !shown && uptime() < end; ) {
        shown = window_event(window, &e, 100) == 1 && e.type == EVENT_FRAME;
    }
    window_close(window);
    return shown;
}

/* The desktop keeps a copy of what is copied, for which it needs descriptors. */
static bool copies_and_pastes(void) {
    struct window_event e;
    int window = window_create(200, 100, "copies", 0);
    bool same = false, came = false;
    if (window < 0) return false;
    clipboard_copy(window, "stress", 6);
    clipboard_ask(window);
    for (uint64_t end = uptime() + SLOW_MS; !came && uptime() < end; ) {
        came = window_event(window, &e, 100) == 1 && e.type == EVENT_PASTE;
    }
    if (came) {
        size_t length = 0;
        char *text = clipboard_take(window, &length);
        same = text && length == 6 && memcmp(text, "stress", 6) == 0;
        free(text);
    }
    window_close(window);
    return same;
}

/* An app that takes every channel it can get, and says nothing on any. */
static bool answers_beside_silent_ones(bool *copies) {
    int ready[2], status;
    char byte;
    if (pipe(ready) < 0) return false;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        if (deny(DENY_SOUND, 0) < 0) _exit(1);
        for (int i = 0; i < 40; i++) channel_connect_wait(DISPLAY_CHANNEL);
        write(ready[1], "", 1);
        for (;;) pause();
    }
    close(ready[1]);
    bool ok = pid > 0 && read(ready[0], &byte, 1) == 1 && list() == 0 && still_draws();
    *copies = copies_and_pastes();
    close(ready[0]);
    if (pid > 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    return ok;
}

static pid_t start(bool liar, uint64_t end) {
    uint64_t seed = next();
    fflush(stdout);
    pid_t pid = fork();
    if (pid != 0) return pid;
    state = seed ? seed : 1;
    if (liar) lie(end);
    play();
    _exit(0);
}

static bool got_too_much;
static int killed;

static void round_of(uint64_t ms) {
    pid_t players[PLAYERS], liars[LIARS];
    uint64_t end = uptime() + ms;
    int status;
    for (int i = 0; i < PLAYERS; i++) players[i] = start(false, end);
    for (int i = 0; i < LIARS; i++) liars[i] = start(true, end);
    while (uptime() < end) {
        meddle();
        int i = below(PLAYERS);
        if (below(10) == 0) {
            kill(players[i], SIGKILL);
            killed++;
        }
        for (i = 0; i < PLAYERS; i++) {
            if (waitpid(players[i], &status, WNOHANG) == players[i]) players[i] = start(false, end);
        }
        usleep(20000);
    }
    for (int i = 0; i < PLAYERS; i++) {
        kill(players[i], SIGKILL);
        waitpid(players[i], NULL, 0);
    }
    for (int i = 0; i < LIARS; i++) {
        waitpid(liars[i], &status, 0);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) got_too_much = true;
    }
    ask((struct display_message){ .type = DISPLAY_WORKSPACE, .key = 0 }, NULL);
    sleep(1);                                   /* the last ones fade out */
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 10;
    long memory = 0, memory_after = 0;
    state = argc > 2 ? strtoull(argv[2], NULL, 0) : 0;
    if (state == 0) getrandom(&state, sizeof(state), 0);
    if (state == 0) state = 1;
    if (seconds < 1) seconds = 1;
    if (seconds > 600) seconds = 600;
    if (geteuid() != 0 || list() != 0) {
        fprintf(stderr, "winstress: run it as root, while the desktop runs\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    printf("winstress: %d seconds, seed %lu\n", seconds, (unsigned long)state);
    int windows_before = window_count;
    round_of(1000);                             /* what it makes once and keeps is not lost */
    int process = process_named("desktop", &memory);
    asked = unanswered = killed = 0;
    slowest = 0;
    round_of((uint64_t)seconds * 1000);
    printf("winstress: %d requests, %d without an answer, the slowest took %u ms; %d programs killed\n",
           asked, unanswered, (unsigned)slowest, killed);
    check("the desktop answers all the time", unanswered == 0 && asked > 0 && slowest < SLOW_MS);
    check("an app gets no more than it may", !got_too_much);
    check("no window stays behind", settled(windows_before));
    check("the desktop did not crash", process > 0 && process_named("desktop", &memory_after) == process);
    /* Every program waits for it, so it goes first; what it starts does not. */
    long dock_memory;
    int dock = process_named("dock", &dock_memory);
    check("the desktop goes before the programs", process > 0 && getpriority(PRIO_PROCESS, process) < 0 &&
          dock > 0 && getpriority(PRIO_PROCESS, dock) == 0);
    printf("winstress: the desktop's memory: %ld KiB before, %ld after\n", memory, memory_after);
    if (memory_after >= memory + LEAK_LIMIT_KB) {
        /* On a slow machine many windows can fade out at once, so that it needs
           more than ever before. It has that now; a leak grows once more. */
        memory = memory_after;
        round_of((uint64_t)seconds * 1000);
        check("again no window stays behind", settled(windows_before));
        check("and the desktop did not crash", process_named("desktop", &memory_after) == process);
        printf("winstress: once more: %ld KiB before, %ld after\n", memory, memory_after);
    }
    check("and gave all memory back", memory_after < memory + LEAK_LIMIT_KB);
    check("it still draws", still_draws());
    bool copies = false;
    check("programs that say nothing keep nobody out", answers_beside_silent_ones(&copies));
    check("nor from the clipboard", copies);
    printf("winstress: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
