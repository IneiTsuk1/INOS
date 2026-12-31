/* Windows (inos.h): the client side of display_protocol.h. A window's
   number is its channel to the display server, so close() closes it and
   poll() waits for its events. */
#include "libc.h"
#include "display_protocol.h"
#include "fcntl.h"
#include "gui.h"
#include "poll.h"
#include "sys/mman.h"
#include "theme.h"

extern int __argc;                  /* inos.c */
extern char **__argv;

#define MAX_WINDOWS 64              /* descriptors: more than a program can have */

struct client_window {
    uint32_t *pixels;               /* mapped by us; NULL: no window here */
    int width, height;
    int id;                         /* the server's number for it */
    struct received { char *text; size_t length; }
        pasted,                     /* EVENT_PASTE brought it: clipboard_take gives it away */
        dropped;                    /* the same for EVENT_DROP and drag_take */
    int drag;                       /* the last EVENT_DRAG's id, for the answer */
    struct display_message *later;  /* events that came while window_ask waited for an answer */
    int later_count;
    bool lent;                      /* window_map gave the pixels to the program: it unmaps them */
};
static struct client_window windows[MAX_WINDOWS];      /* by descriptor */

static struct client_window *get(int window) {
    if (window < 0 || window >= MAX_WINDOWS || windows[window].pixels == NULL) {
        errno = EBADF;
        return NULL;
    }
    return &windows[window];
}

static size_t bytes_of(int width, int height) {
    return (size_t)width * (size_t)height * 4;
}

/* Stop using a window's pixels. The program may still have them. */
static void let_go(struct client_window *w) {
    if (w->pixels && !w->lent) munmap(w->pixels, bytes_of(w->width, w->height));
    free(w->pasted.text);
    free(w->dropped.text);
    free(w->later);
    *w = (struct client_window){ 0 };
}

/* New shared memory, mapped at *memory. The descriptor to send, or -1. */
static int make_shared(size_t bytes, void **memory) {
    static int made;
    char name[32];
    snprintf(name, sizeof(name), "/window-%d-%d", (int)getpid(), __atomic_fetch_add(&made, 1, __ATOMIC_RELAXED));
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -1;
    shm_unlink(name);                           /* only who gets the descriptor finds it */
    void *p = MAP_FAILED;
    if (ftruncate(fd, (off_t)bytes) == 0 && fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) == 0) {
        p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    if (p == MAP_FAILED) {
        close(fd);
        return -1;
    }
    *memory = p;
    return fd;
}

/* New shared pixels, all white. */
static int make_pixels(int width, int height, uint32_t **pixels) {
    void *memory;
    if (width < 1 || height < 1 || width > DISPLAY_MAX_SIDE || height > DISPLAY_MAX_SIDE) {
        errno = EINVAL;
        return -1;
    }
    int fd = make_shared(bytes_of(width, height), &memory);
    if (fd < 0) return -1;
    memset(memory, 0xFF, bytes_of(width, height));
    *pixels = memory;
    return fd;
}

/* Send a message, waiting while the server is busy. */
static int send_message(int window, const struct display_message *m, int fd) {
    ssize_t n;
    do n = channel_send(window, m, sizeof(*m), fd); while (n < 0 && errno == EINTR);
    return n < 0 ? -1 : 0;
}

/* Connect, and send this with new pixels. The channel, or -1. */
static int open_with(struct display_message m) {
    uint32_t *pixels;
    int width = m.width, height = m.height;
    int channel = channel_connect_wait(DISPLAY_CHANNEL);
    if (channel < 0) return -1;                 /* no desktop */
    int fd = make_pixels(width, height, &pixels);
    if (fd < 0) {
        close(channel);
        return -1;
    }
    bool ok = channel < MAX_WINDOWS && send_message(channel, &m, fd) == 0;
    close(fd);                                  /* the mapping and the message keep it */
    if (ok) {
        ssize_t n;
        do n = channel_receive(channel, &m, sizeof(m), NULL); while (n < 0 && errno == EINTR);
        ok = n == sizeof(m) && m.type == DISPLAY_OPENED && m.error == 0;
        if (n == sizeof(m) && m.error) errno = m.error;
        else if (n == 0) errno = ECONNREFUSED;  /* it closed the channel: too many windows */
    }
    if (!ok) {
        int error = errno;
        munmap(pixels, bytes_of(width, height));
        close(channel);
        errno = error;
        return -1;
    }
    let_go(&windows[channel]);                  /* an older one, closed with close() */
    windows[channel] = (struct client_window){ .pixels = pixels, .width = width, .height = height, .id = m.id };
    return channel;
}

/* What a window's icon is at first: the program's name, or for an app
   (apps.h), whose program is often called app.elf, its folder's. */
static void program_icon(char *out, size_t size) {
    const char *path = __argc > 0 ? __argv[0] : "", *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    size_t length = strlen(name);
    if (strcmp(name, "app.elf") == 0 && name > path + 1) {
        const char *end = name - 1;
        for (name = end; name > path && name[-1] != '/'; ) name--;
        length = (size_t)(end - name);
    }
    snprintf(out, size, "%.*s", (int)length, name);
}

static int create(int x, int y, int width, int height, const char *title, int flags, int owner) {
    struct display_message m = { .type = DISPLAY_OPEN, .x = x, .y = y, .width = width, .height = height,
                                 .flags = flags, .id = owner, .version = DISPLAY_VERSION };
    snprintf(m.text, sizeof(m.text), "%s", title);
    int channel = open_with(m);
    if (channel < 0) return -1;
    char name[32];
    program_icon(name, sizeof(name));
    window_icon(channel, name);
    return channel;
}

int window_create_at(int x, int y, int width, int height, const char *title, int flags) {
    return create(x, y, width, height, title, flags & ~WINDOW_DIALOG, 0);
}

int window_dialog(int owner, int width, int height, const char *title, int flags) {
    struct client_window *w = get(owner);
    return w ? create(-1, -1, width, height, title, flags | WINDOW_DIALOG, w->id) : -1;
}

int window_create(int width, int height, const char *title, int flags) {
    return window_create_at(-1, -1, width, height, title, flags);
}

int window_open(int width, int height, const char *title) {
    return window_create(width, height, title, 0);
}

int window_close(int window) {
    struct client_window *w = get(window);
    if (w == NULL) return -1;
    let_go(w);
    return close(window);
}

uint32_t *window_map(int window, int width, int height) {
    struct client_window *w = get(window);
    if (w == NULL) return NULL;
    if (width != w->width || height != w->height) {
        errno = EINVAL;
        return NULL;
    }
    w->lent = true;
    return w->pixels;
}

void window_unmap(uint32_t *pixels, int width, int height) {
    if (pixels == NULL) return;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (windows[i].pixels == pixels) {      /* still its window's: ours to unmap again */
            windows[i].lent = false;
            return;
        }
    }
    munmap(pixels, bytes_of(width, height));
}

int window_update(int window, int x, int y, int width, int height) {
    if (get(window) == NULL) return -1;
    if (width < 0 || height < 0) {
        errno = EINVAL;
        return -1;
    }
    struct display_message m = { .type = DISPLAY_UPDATE, .x = x, .y = y, .width = width, .height = height };
    return send_message(window, &m, -1);
}

int window_resize(int window, int width, int height) {
    struct client_window *w = get(window);
    uint32_t *pixels;
    if (w == NULL) return -1;
    int fd = make_pixels(width, height, &pixels);
    if (fd < 0) return -1;
    int across = width < w->width ? width : w->width, down = height < w->height ? height : w->height;
    for (int y = 0; y < down; y++) {            /* what fits of the old picture */
        memcpy(pixels + (size_t)y * width, w->pixels + (size_t)y * w->width, (size_t)across * 4);
    }
    struct display_message m = { .type = DISPLAY_RESIZE, .width = width, .height = height };
    int result = send_message(window, &m, fd);
    close(fd);
    if (result < 0) {
        munmap(pixels, bytes_of(width, height));
        return -1;
    }
    if (!w->lent) munmap(w->pixels, bytes_of(w->width, w->height));
    w->pixels = pixels;
    w->width = width;
    w->height = height;
    w->lent = false;
    return 0;
}

int window_draw(int window, const uint32_t *pixels) {
    struct client_window *w = get(window);
    if (w == NULL) return -1;
    memcpy(w->pixels, pixels, bytes_of(w->width, w->height));
    return window_update(window, 0, 0, w->width, w->height);
}

int window_title(int window, const char *title) {
    struct display_message m = { .type = DISPLAY_TITLE };
    snprintf(m.text, sizeof(m.text), "%s", title);
    return get(window) ? send_message(window, &m, -1) : -1;
}

int window_icon(int window, const char *name) {
    struct display_message m = { .type = DISPLAY_ICON };
    snprintf(m.text, sizeof(m.text), "%s", name);
    return get(window) ? send_message(window, &m, -1) : -1;
}

int window_frame(int window) {
    struct display_message m = { .type = DISPLAY_FRAME };
    return get(window) ? send_message(window, &m, -1) : -1;
}

/* ---- The clipboard, and drag and drop ---- */

/* Send a message with `length` bytes of text, in shared memory. */
static int send_text(int window, struct display_message *m, const char *text, size_t length) {
    void *memory;
    if (get(window) == NULL) return -1;
    if (length == 0 || length > CLIPBOARD_MAX) {
        errno = EINVAL;
        return -1;
    }
    int fd = make_shared(length, &memory);
    if (fd < 0) return -1;
    memcpy(memory, text, length);
    munmap(memory, length);
    m->width = (int)length;
    int result = send_message(window, m, fd);
    close(fd);
    return result;
}

/* Keep the text that came with an event. */
static void keep(struct received *r, int fd, int bytes) {
    free(r->text);
    *r = (struct received){ 0 };
    if (fd < 0 || bytes < 1 || bytes > CLIPBOARD_MAX) return;
    size_t length = (size_t)bytes;
    void *memory = mmap(NULL, length, PROT_READ, MAP_SHARED, fd, 0);
    if (memory == MAP_FAILED) return;
    r->text = malloc(length + 1);
    if (r->text) {
        memcpy(r->text, memory, length);
        r->text[length] = '\0';
        r->length = length;
    }
    munmap(memory, length);
}

/* Give it to the program: "" if there is none. */
static char *take(struct received *r, size_t *length) {
    char *text = r && r->text ? r->text : strdup("");
    if (length) *length = r && r->text ? r->length : 0;
    if (r) *r = (struct received){ 0 };
    return text;
}

int clipboard_copy(int window, const char *text, size_t length) {
    struct display_message m = { .type = DISPLAY_COPY };
    return send_text(window, &m, text, length);
}

int clipboard_cut(int window, const char *paths, size_t length) {
    struct display_message m = { .type = DISPLAY_COPY, .key = 1 };
    return send_text(window, &m, paths, length);
}

int clipboard_ask(int window) {
    struct display_message m = { .type = DISPLAY_PASTE };
    return get(window) ? send_message(window, &m, -1) : -1;
}

char *clipboard_take(int window, size_t *length) {
    struct client_window *w = get(window);
    return take(w ? &w->pasted : NULL, length);
}

int drag_start(int window, int kind, const char *data, size_t length, const char *label) {
    struct display_message m = { .type = DISPLAY_DRAG, .kind = kind };
    snprintf(m.text, sizeof(m.text), "%s", label);
    return send_text(window, &m, data, length);
}

int drag_accept(int window, bool yes) {
    struct client_window *w = get(window);
    if (w == NULL) return -1;
    struct display_message m = { .type = DISPLAY_ACCEPT, .id = w->drag, .key = yes };
    return send_message(window, &m, -1);
}

char *drag_take(int window, size_t *length) {
    struct client_window *w = get(window);
    return take(w ? &w->dropped : NULL, length);
}

/* ---- Panels (panel.h) ---- */

int panel_open(int which, int width, int height, int clear_rows) {
    return open_with((struct display_message){ .type = DISPLAY_PANEL, .key = which, .width = width, .height = height,
                                               .y = clear_rows, .version = DISPLAY_VERSION });
}

int panel_ask(int window, struct display_message *m, void (*each)(const struct display_message *, void *), void *context) {
    struct client_window *w = get(window);
    if (w == NULL || send_message(window, m, -1) < 0) return -1;
    for (;;) {
        ssize_t n = channel_receive(window, m, sizeof(*m), NULL);
        if (n < 0 && errno == EINTR) continue;
        if (n != sizeof(*m)) {
            errno = EPIPE;                      /* the desktop has gone */
            return -1;
        }
        if (m->type == DISPLAY_DONE) {
            if (m->error) errno = m->error;
            return m->error ? -1 : 0;
        }
        if (m->type != DISPLAY_EVENT) {
            if (each) each(m, context);
            continue;
        }
        struct display_message *more = realloc(w->later, (size_t)(w->later_count + 1) * sizeof(*more));
        if (more == NULL) continue;             /* out of memory: one event less */
        w->later = more;
        w->later[w->later_count++] = *m;
    }
}

static int next_event(int window, struct window_event *e, uint64_t ms) {
    struct client_window *w = get(window);
    if (w == NULL) return -1;
    if (w->later_count > 0) {
        const struct display_message l = w->later[0];
        memmove(w->later, w->later + 1, (size_t)--w->later_count * sizeof(l));
        *e = (struct window_event){ .type = l.event, .key = l.key, .x = l.x, .y = l.y, .buttons = l.buttons,
                                    .wheel = l.wheel, .modifiers = l.modifiers, .kind = l.kind };
        return 1;
    }
    struct pollfd p = { .fd = window, .events = POLLIN };
    int ready = poll(&p, 1, ms > 3600000 ? 3600000 : (int)ms);
    if (ready <= 0) return ready < 0 && errno != EINTR ? -1 : 0;    /* a signal: no event */
    struct display_message m;
    int fd = -1;
    ssize_t n = channel_receive(window, &m, sizeof(m), &fd);
    if (n == sizeof(m) && m.type == DISPLAY_EVENT) {
        if (m.event == EVENT_PASTE) keep(&w->pasted, fd, m.width);
        if (m.event == EVENT_DROP) keep(&w->dropped, fd, m.width);
        if (m.event == EVENT_DRAG) w->drag = m.id;
    }
    if (fd >= 0) close(fd);
    if (n < 0) return -1;
    if (n == 0) {                               /* the desktop has gone: time to end */
        *e = (struct window_event){ .type = EVENT_CLOSE };
        return 1;
    }
    if (n != sizeof(m) || m.type != DISPLAY_EVENT) return 0;
    *e = (struct window_event){ .type = m.event, .key = m.key, .x = m.x, .y = m.y, .buttons = m.buttons,
                                .wheel = m.wheel, .modifiers = m.modifiers, .kind = m.kind };
    return 1;
}

int window_event(int window, struct window_event *e, uint64_t ms) {
    int got = next_event(window, e, ms);
    if (got == 1 && e->type == EVENT_THEME) theme_reload();
    return got;
}

int desktop_ask(struct display_message *m) {
    int desktop = channel_connect_wait(DISPLAY_CHANNEL);
    if (desktop < 0) return -1;
    ssize_t n = send_message(desktop, m, -1);
    while (n == 0) {
        n = channel_receive(desktop, m, sizeof(*m), NULL);
        if (n < 0 && errno == EINTR) n = 0;
        else if (n == 0) break;
    }
    int error = n == sizeof(*m) ? m->error : n < 0 ? errno : EPIPE;    /* it closed the channel */
    close(desktop);
    errno = error;
    return error ? -1 : 0;
}

int notify(const char *title, const char *text, const char *icon) {
    struct display_message m = { .type = DISPLAY_NOTIFY, .version = DISPLAY_VERSION };
    snprintf(m.text, NOTICE_TEXT_AT, "%s", title);
    snprintf(m.text + NOTICE_TEXT_AT, NOTICE_ICON_AT - NOTICE_TEXT_AT, "%s", text);
    snprintf(m.text + NOTICE_ICON_AT, sizeof(m.text) - NOTICE_ICON_AT, "%s", icon);
    int desktop = channel_connect_wait(DISPLAY_CHANNEL);
    if (desktop < 0) return -1;
    int result = send_message(desktop, &m, -1);
    close(desktop);
    return result;
}
