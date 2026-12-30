/* wintest: checks programs' windows (items 62 and 63) from the inside.

     wintest          shared pixels, partial updates, focus, resizing: a
                      line per check, and "wintest: ok" if all passed
     wintest serve N  keep a resizable window open for N seconds, taking
                      every size the desktop asks for (EVENT_RESIZE), so
                      the shell can resize it with "windows resize"
     wintest ui N [TEXT]
                      a toolkit window (item 65) for N seconds: a text box
                      (with TEXT in it) and a Save button; Enter in the
                      box, or Save, writes its text to /tmp/typed.txt (Save adds
                      " clicked"), so the host-side tests can follow it
     wintest drag N   a window for N seconds from which a file with an odd
                      name can be dragged, and which takes nothing itself.
                      What it is told goes to /tmp/drag.txt */
#include "libc.h"
#include "gui.h"
#include "ui.h"
#include "fcntl.h"
#include "display_protocol.h"
#include "poll.h"
#include "sys/mman.h"

#define W 200
#define H 100
#define RED  RGB(220, 38, 38)
#define BLUE RGB(37, 99, 235)

static int failures;

static void check(const char *what, bool ok) {
    printf("wintest: %s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok) failures++;
}

/* Wait up to ms for an event of this type; true if one came. */
static bool wait_for(int window, int type, struct window_event *e, int ms) {
    while (ms > 0) {
        if (window_event(window, e, 50) == 1 && e->type == type) return true;
        ms -= 50;
    }
    return false;
}

static void fill_all(uint32_t *p, int w, int h, uint32_t colour) {
    struct picture pic = { p, w, h };
    fill(&pic, 0, 0, w, h, colour);
}

static int serve(int seconds) {
    int window = window_create(W, H, "wintest", WINDOW_RESIZABLE);
    if (window < 0) {
        printf("wintest: no desktop (type desktop first)\n");
        return 1;
    }
    int w = W, h = H;
    uint32_t *pixels = window_map(window, w, h);
    if (pixels == NULL) return 1;
    fill_all(pixels, w, h, BLUE);
    window_update(window, 0, 0, w, h);
    uint64_t end = (uint64_t)time(NULL) + (uint64_t)seconds;
    struct window_event e;
    while ((uint64_t)time(NULL) < end) {
        if (window_event(window, &e, 100) != 1) continue;
        if (e.type == EVENT_CLOSE) break;
        if (e.type == EVENT_RESIZE) {
            if (window_resize(window, e.x, e.y) < 0) continue;
            window_unmap(pixels, w, h);
            w = e.x;
            h = e.y;
            pixels = window_map(window, w, h);
            if (pixels == NULL) return 1;
            fill_all(pixels, w, h, BLUE);
            window_update(window, 0, 0, w, h);
            printf("wintest: resized to %dx%d\n", w, h);
        }
    }
    close(window);
    return 0;
}

static void save(const char *text, const char *extra) {
    int fd = open("/tmp/typed.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    write(fd, text, strlen(text));
    write(fd, extra, strlen(extra));
    write(fd, "\n", 1);
    close(fd);
}

static int toolkit(int seconds, const char *start) {
    struct ui ui;
    struct ui_widget label = UI_LABEL_INIT("Type, then Enter or Save:");
    struct ui_widget box = UI_TEXTBOX_INIT, button = UI_BUTTON_INIT("Save");
    if (ui_open(&ui, "wintest ui", 360, 120, WINDOW_RESIZABLE) < 0) {
        printf("wintest: no desktop (type desktop first)\n");
        return 1;
    }
    if (start) ui_text_set(&box, start);
    ui_add(&ui, &box);                          /* the text box gets the keys first */
    ui_add(&ui, &button);
    ui_add(&ui, &label);
    uint64_t end = (uint64_t)time(NULL) + (uint64_t)seconds;
    bool placed = false;
    while ((uint64_t)time(NULL) < end) {
        if (!placed) {                          /* where things go, for the window's size */
            ui_place(&label, 12, 12, ui.width - 24, 20);
            ui_place(&box, 12, 40, ui.width - 24 - 90, 28);
            ui_place(&button, ui.width - 12 - 80, 40, 80, 28);
            ui_draw(&ui);
            placed = true;
        }
        struct ui_action a = ui_wait(&ui, 200);
        if (a.kind == UI_CLOSED) break;
        if (a.kind == UI_RESIZED) placed = false;
        if (a.kind == UI_ENTERED) save(box.text, "");
        if (a.kind == UI_CLICKED) save(box.text, " clicked");
    }
    ui_close(&ui);
    return 0;
}

#define DRAGGED "/tmp/it's here.txt"

static int drag(int seconds) {
    int window = window_create(W, H, "dragtest", 0);
    FILE *file = fopen(DRAGGED, "w"), *log = fopen("/tmp/drag.txt", "w");
    if (window < 0 || file == NULL || log == NULL) return 1;
    fputs("found it\n", file);
    fclose(file);
    uint64_t end = (uint64_t)time(NULL) + (uint64_t)seconds;
    struct window_event e;
    bool down = false, over = false;
    while ((uint64_t)time(NULL) < end) {
        if (window_event(window, &e, 100) != 1) continue;
        if (e.type == EVENT_CLOSE) break;
        if (e.type == EVENT_MOUSE) {
            if (!down && (e.buttons & MOUSE_LEFT)) {
                drag_start(window, DRAG_FILES, DRAGGED "\n", strlen(DRAGGED "\n"), "One file");
            }
            down = e.buttons & MOUSE_LEFT;
        }
        if (e.type == EVENT_DRAG) {
            drag_accept(window, false);
            if (!over) fprintf(log, "over, kind %d\n", e.kind);
            over = true;
        }
        if (e.type == EVENT_DRAG_LEAVE) {
            fprintf(log, "left\n");
            over = false;
        }
        if (e.type == EVENT_DROP) fprintf(log, "dropped\n");
        if (e.type == EVENT_DRAG_END) {
            fprintf(log, "ended %d\n", e.key);
            down = false;
        }
        fflush(log);
    }
    window_close(window);
    fclose(log);
    return 0;
}

/* ---- Programs that do not play by the rules: the display server must not mind ---- */

/* Shared memory of `bytes`, sealed or not. */
static int memory_of(size_t bytes, bool sealed) {
    int fd = shm_open("/wintest", O_RDWR | O_CREAT | O_EXCL, 0600);
    shm_unlink("/wintest");
    ftruncate(fd, (off_t)bytes);
    if (sealed) fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK);
    return fd;
}

/* Send one message on a new channel. The channel. */
static int say(struct display_message *m, size_t length, int fd) {
    int c = channel_connect(DISPLAY_CHANNEL);
    channel_send(c, m, length, fd);
    if (fd >= 0) close(fd);
    return c;
}

/* The error in the answer; -1 if the server closed the channel instead. */
static int answer(int c) {
    struct display_message m;
    ssize_t n = channel_receive(c, &m, sizeof(m), NULL);
    close(c);
    return n == sizeof(m) && m.type == DISPLAY_OPENED ? m.error : -1;
}

static bool still_works(void) {
    int window = window_create(W, H, "still here", 0);
    struct window_event e;
    bool ok = window >= 0 && wait_for(window, EVENT_FOCUS, &e, 5000);
    window_close(window);
    return ok;
}

static void rogues(void) {
    struct display_message open = { .type = DISPLAY_OPEN, .version = DISPLAY_VERSION, .x = -1, .width = W,
                                    .height = H, .text = "rogue" };
    size_t bytes = W * H * 4;
    int fd = memory_of(bytes, true);
    check("sealed memory cannot shrink, only grow",
          ftruncate(fd, 0) == -1 && errno == EPERM && ftruncate(fd, 2 * (off_t)bytes) == 0);
    close(fd);
    check("pixels that could shrink are refused", answer(say(&open, sizeof(open), memory_of(bytes, false))) == EINVAL);
    check("so are too few of them", answer(say(&open, sizeof(open), memory_of(bytes - 4096, true))) == EINVAL);
    check("and none at all", answer(say(&open, sizeof(open), -1)) == EINVAL);
    struct display_message odd = open;
    odd.width = odd.height = 0x7FFFFFFF;
    check("and an impossible size", answer(say(&odd, sizeof(odd), memory_of(bytes, true))) == EINVAL);
    check("half a message ends the channel", answer(say(&open, 7, -1)) == -1);
    odd = (struct display_message){ .type = DISPLAY_UPDATE, .width = 10, .height = 10 };
    check("so does drawing without a window", answer(say(&odd, sizeof(odd), -1)) == -1);

    int odd_one = window_create(W, H, "odd", 0);
    odd = (struct display_message){ .type = DISPLAY_ACCEPT, .id = 0x7FFFFFFF, .key = 1 };
    channel_send(odd_one, &odd, sizeof(odd), -1);
    odd = (struct display_message){ .type = DISPLAY_DRAG, .kind = 77, .width = -5 };
    channel_send(odd_one, &odd, sizeof(odd), -1);
    struct window_event e;
    check("dragging nothing, and answering when nobody asked, do no harm",
          wait_for(odd_one, EVENT_DRAG_END, &e, 2000) && e.key == 0 && still_works());
    window_close(odd_one);

    /* One that never reads its events: many times more than fit. */
    int deaf = window_create(W, H, "deaf", 0);
    odd = (struct display_message){ .type = DISPLAY_UPDATE, .x = -0x7FFFFFFF, .y = 5,
                                    .width = 0x7FFFFFFF, .height = 0x7FFFFFFF };
    channel_send(deaf, &odd, sizeof(odd), -1);
    int manager = channel_connect(DISPLAY_CHANNEL);
    struct display_message m = { .type = DISPLAY_LIST };
    int id = 0;
    channel_send(manager, &m, sizeof(m), -1);
    while (channel_receive(manager, &m, sizeof(m), NULL) == sizeof(m) && m.type == DISPLAY_WINDOW) {
        if (strcmp(m.text, "deaf") == 0) id = m.id;
    }
    bool all = id != 0;
    for (int i = 0; i < 200 && all; i++) {
        m = (struct display_message){ .type = i % 2 ? DISPLAY_RESTORE : DISPLAY_MINIMISE, .id = id };
        all = channel_send(manager, &m, sizeof(m), -1) == sizeof(m) &&
              channel_receive(manager, &m, sizeof(m), NULL) == sizeof(m) && m.error == 0;
    }
    close(manager);
    check("a program that reads no events stops nobody", all && still_works());
    window_close(deaf);

    int many[30], count = 0;
    while (count < 26 && (many[count] = window_create(130, 50, "many", 0)) >= 0) count++;
    check("too many windows are refused, not fatal", count > 8 && count < 26);
    while (count > 0) window_close(many[--count]);
    usleep(300000);
    check("and there is room again", still_works());
}

/* ---- The clipboard, and dialogs ---- */

/* Ask for what was copied, and wait for it. */
static char *paste(int window, size_t *length) {
    struct window_event e;
    if (clipboard_ask(window) < 0 || !wait_for(window, EVENT_PASTE, &e, 2000)) return NULL;
    return clipboard_take(window, length);
}

static bool pastes(int window, const char *want, size_t length) {
    size_t n;
    char *text = paste(window, &n);
    bool ok = text && n == length && memcmp(text, want, n) == 0;
    free(text);
    return ok;
}

static void clipboard(void) {
    struct window_event e;
    int first = window_create(W, H, "copies", 0);
    wait_for(first, EVENT_FOCUS, &e, 2000);
    check("text is copied and pasted", clipboard_copy(first, "gr\xC3\xBC\xC3\x9F" "e", 7) == 0 &&
          pastes(first, "gr\xC3\xBC\xC3\x9F" "e", 7));
    static char big[CLIPBOARD_MAX];
    for (size_t i = 0; i < sizeof(big); i++) big[i] = (char)('a' + i % 26);
    check("a megabyte too", clipboard_copy(first, big, sizeof(big)) == 0 && pastes(first, big, sizeof(big)));
    check("but not more, and not nothing", clipboard_copy(first, big, sizeof(big) + 1) == -1 &&
          clipboard_copy(first, big, 0) == -1);

    int second = window_create(W, H, "pastes", 0);      /* it has the keys now */
    wait_for(second, EVENT_FOCUS, &e, 2000);
    clipboard_copy(first, "stolen", 6);
    check("a window without the keys cannot copy", pastes(first, "", 0) && pastes(second, big, sizeof(big)));
    check("nor see what is there", pastes(first, "", 0));
    clipboard_copy(second, "kept", 4);
    window_close(second);
    wait_for(first, EVENT_FOCUS, &e, 2000);
    check("what a closed window copied is still there", pastes(first, "kept", 4));

    /* What the server hands out must be for reading only. */
    struct display_message m = { .type = DISPLAY_PASTE };
    int fd = -1;
    channel_send(first, &m, sizeof(m), -1);
    while (channel_receive(first, &m, sizeof(m), &fd) == sizeof(m) && m.event != EVENT_PASTE) { }
    void *map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    check("a program cannot change what others paste",
          fd >= 0 && mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED &&
          map != MAP_FAILED && mprotect(map, 4096, PROT_READ | PROT_WRITE) == -1 && ftruncate(fd, 8192) == -1);
    munmap(map, 4096);
    close(fd);
    m = (struct display_message){ .type = DISPLAY_COPY, .width = 5000 };
    channel_send(first, &m, sizeof(m), fd = memory_of(4096, true));
    close(fd);
    channel_send(first, &m, sizeof(m), fd = memory_of(8192, false));
    close(fd);
    channel_send(first, &m, sizeof(m), -1);
    check("bad copies are not taken", pastes(first, "kept", 4));
    window_close(first);
}

/* The window's line in the list; type 0 if it is not there. */
static struct display_message find_window(const char *title) {
    struct display_message m = { .type = DISPLAY_LIST }, found = { 0 };
    int manager = channel_connect(DISPLAY_CHANNEL);
    channel_send(manager, &m, sizeof(m), -1);
    while (channel_receive(manager, &m, sizeof(m), NULL) == sizeof(m) && m.type == DISPLAY_WINDOW) {
        if (strcmp(m.text, title) == 0) found = m;
    }
    close(manager);
    return found;
}

static void manage(int type, int id) {
    struct display_message m = { .type = type, .id = id };
    int manager = channel_connect(DISPLAY_CHANNEL);
    channel_send(manager, &m, sizeof(m), -1);
    channel_receive(manager, &m, sizeof(m), NULL);
    close(manager);
}

static void dialogs(void) {
    struct window_event e;
    int owner = window_create_at(300, 200, 300, 200, "has a dialog", 0);
    wait_for(owner, EVENT_FOCUS, &e, 2000);
    int dialog = window_dialog(owner, 100, 60, "the dialog", 0);
    check("a dialog gets the keys", dialog >= 0 && wait_for(dialog, EVENT_FOCUS, &e, 2000) && e.key == 1);
    struct display_message o = find_window("has a dialog"), d = find_window("the dialog");
    check("it opens in the middle of its window", d.x == o.x + 100 && d.y == o.y + 70);
    manage(DISPLAY_RAISE, o.id);
    check("raising that window keeps the dialog on top", find_window("the dialog").flags & DISPLAY_FOCUSED);
    manage(DISPLAY_MINIMISE, o.id);
    check("they are minimised together", (find_window("the dialog").flags & DISPLAY_MINIMISED) &&
          (find_window("has a dialog").flags & DISPLAY_MINIMISED));
    manage(DISPLAY_RESTORE, d.id);
    check("and come back together", !(find_window("has a dialog").flags & DISPLAY_MINIMISED) &&
          (find_window("the dialog").flags & DISPLAY_FOCUSED));
    fflush(NULL);
    int status = 1;
    pid_t pid = fork();
    if (pid == 0) {
        /* Another program's window cannot be made to wait for us. */
        struct display_message open = { .type = DISPLAY_OPEN, .version = DISPLAY_VERSION, .x = -1, .width = W,
                                        .height = H, .flags = WINDOW_DIALOG, .id = d.id, .text = "intruder" };
        int c = say(&open, sizeof(open), memory_of(W * H * 4, true));
        struct display_message m;
        channel_receive(c, &m, sizeof(m), NULL);
        manage(DISPLAY_RAISE, o.id);
        _exit(m.error == 0 && (find_window("the dialog").flags & DISPLAY_FOCUSED) ? 0 : 1);
    }
    waitpid(pid, &status, 0);
    check("no dialogs for other programs' windows", status == 0);
    window_close(owner);
    usleep(200000);
    check("a dialog outlives its window", find_window("the dialog").type != 0 && find_window("has a dialog").type == 0);
    window_close(dialog);
}

/* Wait for `n` frames, one after the other: how many ms that took, or -1. */
static int64_t frames(int window, int n) {
    struct window_event e;
    uint64_t start = uptime();
    for (int i = 0; i < n; i++) if (window_frame(window) < 0 || !wait_for(window, EVENT_FRAME, &e, 3000)) return -1;
    return (int64_t)(uptime() - start);
}

static void pacing(void) {
    int window = window_create(W, H, "paced", 0);
    int64_t shown = frames(window, 30);         /* 60 a second: 500 ms, and more on a busy machine */
    manage(DISPLAY_MINIMISE, find_window("paced").id);
    int64_t hides = frames(window, 3);
    printf("wintest: 30 frames took %d ms, 3 of a hidden window %d ms\n", (int)shown, (int)hides);
    check("a program is told when to draw, 60 times a second at most", shown >= 450);
    check("and once a second while its window is hidden", hides >= 1500);
    window_icon(window, "../etc/passwd");       /* not a name: the icon for any program */
    window_icon(window, "");
    check("an odd icon does no harm", still_works());
    window_close(window);
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "serve") == 0) return serve(atoi(argv[2]));
    if (argc == 3 && strcmp(argv[1], "drag") == 0) return drag(atoi(argv[2]));
    if ((argc == 3 || argc == 4) && strcmp(argv[1], "ui") == 0) return toolkit(atoi(argv[2]), argv[3]);

    int window = window_create(W, H, "wintest", WINDOW_RESIZABLE);
    if (window < 0) {
        printf("wintest: no desktop (type desktop first)\n");
        return 1;
    }
    struct window_event e;
    int plain = window_dialog(window, 50, 50, "small", 0);
    check("a window can have a new title", window_title(plain, "gr\xC3\xB6\xC3\x9F" "er") == 0 &&
          find_window("gr\xC3\xB6\xC3\x9F" "er").type != 0 && find_window("small").type == 0);
    window_close(plain);
    check("a new window gets the keys (EVENT_FOCUS)", wait_for(window, EVENT_FOCUS, &e, 2000) && e.key == 1);

    uint32_t *pixels = window_map(window, W, H);
    check("its pixels can be mapped", pixels != NULL);
    if (pixels == NULL) return 1;
    bool white = true;
    for (int i = 0; i < W * H; i++) white &= (pixels[i] & 0xFFFFFF) == 0xFFFFFF;
    check("they start white", white);
    fill_all(pixels, W, H, RED);
    check("showing a part of them", window_update(window, 10, 10, 50, 20) == 0);
    check("showing all of them", window_update(window, 0, 0, W, H) == 0);
    check("a part past the edges is cut, not refused", window_update(window, -20, -20, 1000, 1000) == 0);
    check("a negative width is refused", window_update(window, 0, 0, -1, 5) < 0);

    /* The old way still works, and lands in the same pixels. */
    uint32_t *picture = malloc(W * H * 4);
    fill_all(picture, W, H, BLUE);
    check("window_draw still works", window_draw(window, picture) == 0);
    check("... and writes the shared pixels", (pixels[W * H / 2] & 0xFFFFFF) == BLUE);
    fill_all(pixels, W, H, RED);

    /* A new size: new pages, with what fitted of the old picture. */
    check("resizing to 300x150", window_resize(window, 300, 150) == 0);
    check("the old mapping still works", (pixels[0] & 0xFFFFFF) == RED);
    uint32_t *bigger = window_map(window, 300, 150);
    check("the new pixels can be mapped", bigger != NULL);
    if (bigger) {
        check("the old picture was kept", (bigger[0] & 0xFFFFFF) == RED && (bigger[99 * 300 + 199] & 0xFFFFFF) == RED);
        check("the new part is white", (bigger[149 * 300 + 299] & 0xFFFFFF) == 0xFFFFFF);
        fill_all(bigger, 300, 150, BLUE);
        check("showing the new pixels", window_update(window, 0, 0, 300, 150) == 0);
    }
    check("a size too big is refused", window_resize(window, 5000, 100) < 0);
    window_unmap(pixels, W, H);
    window_unmap(bigger, 300, 150);
    check("a closed desktop window number is not a window", window_update(999, 0, 0, 1, 1) < 0);
    free(picture);
    window_close(window);
    clipboard();
    dialogs();
    pacing();
    rogues();
    printf("wintest: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
