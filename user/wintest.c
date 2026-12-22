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
                      " clicked"), so the host-side tests can follow it */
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
    if (start) snprintf(box.text, sizeof(box.text), "%s", start);
    box.cursor = (int)strlen(box.text);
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
    struct display_message open = { .type = DISPLAY_OPEN, .x = -1, .width = W, .height = H, .text = "rogue" };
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

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "serve") == 0) return serve(atoi(argv[2]));
    if ((argc == 3 || argc == 4) && strcmp(argv[1], "ui") == 0) return toolkit(atoi(argv[2]), argv[3]);

    int window = window_create(W, H, "wintest", WINDOW_RESIZABLE);
    if (window < 0) {
        printf("wintest: no desktop (type desktop first)\n");
        return 1;
    }
    struct window_event e;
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
    rogues();
    printf("wintest: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
