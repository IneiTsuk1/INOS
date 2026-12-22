/* Windows (inos.h): the client side of display_protocol.h. A window's
   number is its channel to the display server, so close() closes it and
   poll() waits for its events. */
#include "libc.h"
#include "display_protocol.h"
#include "fcntl.h"
#include "gui.h"
#include "poll.h"
#include "sys/mman.h"

#define MAX_WINDOWS 64              /* descriptors: more than a program can have */

struct client_window {
    uint32_t *pixels;               /* mapped by us; NULL: no window here */
    int width, height;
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
    w->pixels = NULL;
    w->lent = false;
}

/* New shared pixels, all white. The descriptor to send, or -1. */
static int make_pixels(int width, int height, uint32_t **pixels) {
    if (width < 1 || height < 1 || width > DISPLAY_MAX_SIDE || height > DISPLAY_MAX_SIDE) {
        errno = EINVAL;
        return -1;
    }
    static int made;
    char name[32];
    snprintf(name, sizeof(name), "/window-%d-%d", (int)getpid(), __atomic_fetch_add(&made, 1, __ATOMIC_RELAXED));
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -1;
    shm_unlink(name);                           /* only who gets the descriptor finds it */
    size_t bytes = bytes_of(width, height);
    void *p = MAP_FAILED;
    if (ftruncate(fd, (off_t)bytes) == 0 && fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) == 0) {
        p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    if (p == MAP_FAILED) {
        close(fd);
        return -1;
    }
    *pixels = p;
    memset(p, 0xFF, bytes);
    return fd;
}

/* Send a message, waiting while the server is busy. */
static int send_message(int window, const struct display_message *m, int fd) {
    ssize_t n;
    do n = channel_send(window, m, sizeof(*m), fd); while (n < 0 && errno == EINTR);
    return n < 0 ? -1 : 0;
}

int window_create_at(int x, int y, int width, int height, const char *title, int flags) {
    uint32_t *pixels;
    int channel = channel_connect(DISPLAY_CHANNEL);
    if (channel < 0) return -1;                 /* no desktop */
    int fd = make_pixels(width, height, &pixels);
    if (fd < 0) {
        close(channel);
        return -1;
    }
    struct display_message m = { .type = DISPLAY_OPEN, .x = x, .y = y, .width = width, .height = height,
                                 .flags = flags };
    snprintf(m.text, sizeof(m.text), "%s", title);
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
    windows[channel] = (struct client_window){ pixels, width, height, false };
    return channel;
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
    let_go(w);
    *w = (struct client_window){ pixels, width, height, false };
    return 0;
}

int window_draw(int window, const uint32_t *pixels) {
    struct client_window *w = get(window);
    if (w == NULL) return -1;
    memcpy(w->pixels, pixels, bytes_of(w->width, w->height));
    return window_update(window, 0, 0, w->width, w->height);
}

int window_event(int window, struct window_event *e, uint64_t ms) {
    if (get(window) == NULL) return -1;
    struct pollfd p = { .fd = window, .events = POLLIN };
    int ready = poll(&p, 1, ms > 3600000 ? 3600000 : (int)ms);
    if (ready <= 0) return ready < 0 && errno != EINTR ? -1 : 0;    /* a signal: no event */
    struct display_message m;
    ssize_t n = channel_receive(window, &m, sizeof(m), NULL);
    if (n < 0) return -1;
    if (n == 0) {                               /* the desktop has gone: time to end */
        *e = (struct window_event){ .type = EVENT_CLOSE };
        return 1;
    }
    if (n != sizeof(m) || m.type != DISPLAY_EVENT) return 0;
    *e = (struct window_event){ .type = m.event, .key = m.key, .x = m.x, .y = m.y, .buttons = m.buttons };
    return 1;
}
