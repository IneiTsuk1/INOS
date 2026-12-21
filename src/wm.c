#include "wm.h"
#include "bmp.h"
#include "console.h"
#include "heap.h"
#include "keyboard.h"
#include "lock.h"
#include "mouse.h"
#include "mutex.h"
#include "print.h"
#include "rtc.h"
#include "string.h"
#include "thread.h"
#include "timer.h"

#define TITLE_H    24               /* the title bar, above the drawing area   */
#define BORDER     3                /* the frame on the other three sides      */
#define SHADOW     6                /* how far the shadow reaches right and down */
#define CLOSE_SIZE 16
#define TOP_BAR    28               /* the bar along the top of the desktop    */

struct window {
    int id;
    char title[32];
    int x, y;                       /* the frame's top left corner, on the screen */
    struct canvas content;          /* the drawing area, kmalloc'd               */
    volatile uint64_t drawn;        /* wm_show adds one                          */
    uint64_t shown;                 /* `drawn` when we last put it on the screen */
    volatile bool close_requested;  /* its close box was clicked                 */
    volatile bool closed;           /* wm_close: take it away and free it        */
    bool closable;                  /* has a close box (the terminal has not)    */
    bool ours;                      /* the desktop itself drew it: close it at once */
    struct window *next;            /* the window just above this one            */

    /* Step 56: input for the program that owns the window. The compositor
       adds events; the program takes them in the event system call. */
#define EVENT_QUEUE 64
    struct window_event events[EVENT_QUEUE];
    uint32_t events_head, events_tail;
    struct lock events_lock;
    bool close_sent;                /* EVENT_CLOSE is queued already */
};

static struct mutex wm_lock;        /* guards the list, and every window's x and y */
MUTEX_STATS(wm, &wm_lock, "windows");
static struct window *bottom;       /* the list, bottom window first; the last one is
                                       on top, and gets the keys                  */
static struct window *terminal;     /* where the shell is                         */
static struct canvas *back;         /* gfx's back buffer                          */
static struct canvas background;    /* wallpaper and top bar, made once           */
static volatile bool running, stopping;
static int next_id = 1;

static int frame_width(const struct window *w)  { return w->content.width + 2 * BORDER; }
static int frame_height(const struct window *w) { return w->content.height + TITLE_H + BORDER; }

/* ---- Damage: the parts of the screen to compose again ---------------------- */

struct rect { int x, y, w, h; };
#define MAX_DAMAGE 16
static struct rect damage[MAX_DAMAGE];
static int damage_count;

static void add_damage(int x, int y, int w, int h) {
    if (damage_count == MAX_DAMAGE) {
        /* No room: make one rectangle around all of them. It covers more
           than needed, but only costs a little extra copying. */
        int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
        for (int i = 0; i < damage_count; i++) {
            struct rect *r = &damage[i];
            if (r->x < x0) x0 = r->x;
            if (r->y < y0) y0 = r->y;
            if (r->x + r->w > x1) x1 = r->x + r->w;
            if (r->y + r->h > y1) y1 = r->y + r->h;
        }
        damage[0] = (struct rect){ x0, y0, x1 - x0, y1 - y0 };
        damage_count = 1;
        return;
    }
    damage[damage_count++] = (struct rect){ x, y, w, h };
}

static void damage_window(const struct window *w) {
    add_damage(w->x, w->y, frame_width(w) + SHADOW, frame_height(w) + SHADOW);
}

/* ---- Keys: the keyboard interrupt hands us keys for other windows ---------- */

#define KEY_QUEUE 64
static int keys[KEY_QUEUE];
static uint32_t keys_head, keys_tail;
static struct lock keys_lock;       /* a spinlock: the interrupt handler takes it */
static volatile bool terminal_on_top = true;

/* Runs in the keyboard interrupt, so it must not sleep or take wm_lock.
   It only looks at one flag, and queues the key for the compositor. */
static bool key_sink(int key) {
    if (terminal_on_top) return false;      /* the shell reads it, as before */
    lock_acquire(&keys_lock);
    uint32_t next = (keys_head + 1) % KEY_QUEUE;
    if (next != keys_tail) {
        keys[keys_head] = key;
        keys_head = next;
    }
    lock_release(&keys_lock);
    return true;
}

static bool take_key(int *key) {
    lock_acquire(&keys_lock);
    bool have = keys_head != keys_tail;
    if (have) {
        *key = keys[keys_tail];
        keys_tail = (keys_tail + 1) % KEY_QUEUE;
    }
    lock_release(&keys_lock);
    return have;
}

/* ---- Events (step 56) --------------------------------------------------------- */

static void send_event(struct window *w, struct window_event e) {
    if (w->ours || w == terminal) return;          /* nobody reads those */
    lock_acquire(&w->events_lock);
    uint32_t next = (w->events_head + 1) % EVENT_QUEUE;
    if (next != w->events_tail) {                  /* full: the program is behind; drop it */
        w->events[w->events_head] = e;
        w->events_head = next;
    }
    lock_release(&w->events_lock);
}

static void send_close(struct window *w) {
    if (w->close_sent) return;
    w->close_sent = true;
    send_event(w, (struct window_event){ .type = EVENT_CLOSE });
}

bool wm_next_event(struct window *w, struct window_event *e) {
    lock_acquire(&w->events_lock);
    bool have = w->events_head != w->events_tail;
    if (have) {
        *e = w->events[w->events_tail];
        w->events_tail = (w->events_tail + 1) % EVENT_QUEUE;
    }
    lock_release(&w->events_lock);
    return have;
}

/* ---- Composing: wallpaper, then windows from the bottom up ------------------ */

static void draw_window(struct canvas *on, const struct window *w, bool on_top, int ox, int oy) {
    int x = w->x - ox, y = w->y - oy, fw = frame_width(w), fh = frame_height(w);
    gfx_fill_alpha(on, x + SHADOW, y + SHADOW, fw, fh, RGB(0, 0, 0), 90);
    gfx_fill(on, x, y, fw, fh, on_top ? RGB(37, 99, 235) : RGB(71, 85, 105));
    gfx_text(on, x + 10, y + 8, w->title, RGB(255, 255, 255), 1);
    if (w->closable) {
        int cx = x + fw - CLOSE_SIZE - 5, cy = y + 4;
        gfx_fill(on, cx, cy, CLOSE_SIZE, CLOSE_SIZE, RGB(239, 68, 68));
        gfx_line(on, cx + 4, cy + 4, cx + 11, cy + 11, RGB(255, 255, 255));
        gfx_line(on, cx + 11, cy + 4, cx + 4, cy + 11, RGB(255, 255, 255));
    }
    gfx_blit(on, x + BORDER, y + TITLE_H, &w->content);
}

/* Build the rectangle r again in the back buffer, and show it. Everything
   is drawn on `view`, a part of the back buffer that is exactly r, so
   nothing can spill outside it. */
static void compose(struct rect r) {
    struct canvas view = gfx_part(back, r.x, r.y, r.w, r.h);
    if (view.width == 0) return;
    size_t offset = (size_t)(view.pixels - back->pixels);      /* where the part starts */
    int x = (int)(offset % (size_t)back->pitch), y = (int)(offset / (size_t)back->pitch);

    struct canvas wallpaper = gfx_part(&background, x, y, view.width, view.height);
    gfx_blit(&view, 0, 0, &wallpaper);
    for (struct window *w = bottom; w; w = w->next) draw_window(&view, w, w->next == NULL, x, y);
    gfx_present(x, y, view.width, view.height);
}

/* ---- Windows ----------------------------------------------------------------- */

static struct window *top_window(void) {
    struct window *w = bottom;
    while (w && w->next) w = w->next;
    return w;
}

/* Move w to the top of the pile. Both it and the old top window change
   colour, so both need drawing again. */
static void raise(struct window *w) {
    struct window *old_top = top_window();
    if (old_top == w) return;
    struct window **p = &bottom;
    while (*p != w) p = &(*p)->next;
    *p = w->next;                   /* take it out ... */
    w->next = NULL;
    old_top->next = w;              /* ... and put it after the old top */
    damage_window(old_top);
    damage_window(w);
}

/* The top-most window whose frame contains (x, y), or NULL. */
static struct window *window_at(int x, int y) {
    struct window *hit = NULL;
    for (struct window *w = bottom; w; w = w->next) {
        if (x >= w->x && y >= w->y && x < w->x + frame_width(w) && y < w->y + frame_height(w)) hit = w;
    }
    return hit;
}

struct window *wm_open(const char *title, int x, int y, int width, int height) {
    if (!running || width <= 0 || height <= 0 || width > 4096 || height > 4096) return NULL;
    struct window *w = kmalloc(sizeof(*w));
    uint32_t *pixels = kmalloc((size_t)width * height * 4);
    if (w == NULL || pixels == NULL) {
        kfree(w);
        kfree(pixels);
        return NULL;
    }
    memset(w, 0, sizeof(*w));
    if (x < 0) {
        /* Let the desktop choose: three places in a row below the
           terminal, then the same three again a little lower and to the
           right, so no window hides another completely. Two programs can
           open windows at once, so take the number atomically. */
        static int opened;
        int n = __atomic_fetch_add(&opened, 1, __ATOMIC_RELAXED);
        int round = (n / 3) % 4;
        x = 40 + 340 * (n % 3) + 24 * round;
        y = 440 + 24 * round;
    }
    size_t length = strlen(title);
    if (length >= sizeof(w->title)) length = sizeof(w->title) - 1;
    memcpy(w->title, title, length);
    w->x = x;
    w->y = y < TOP_BAR ? TOP_BAR : y;
    w->content = (struct canvas){ pixels, width, height, width };
    gfx_fill(&w->content, 0, 0, width, height, RGB(255, 255, 255));
    w->closable = true;

    mutex_lock(&wm_lock);
    w->id = next_id++;
    struct window *old_top = top_window();
    if (old_top) {
        old_top->next = w;          /* a new window opens on top */
        damage_window(old_top);
    } else {
        bottom = w;
    }
    damage_window(w);
    mutex_unlock(&wm_lock);
    return w;
}

struct canvas *wm_canvas(struct window *w) {
    return &w->content;
}

void wm_show(struct window *w) {
    __atomic_add_fetch(&w->drawn, 1, __ATOMIC_RELEASE);
}

bool wm_close_requested(struct window *w) {
    return w->close_requested;
}

void wm_close(struct window *w) {
    w->closed = true;               /* the compositor does the rest */
}

void wm_list(void) {
    if (!running) {
        kprintf("The desktop is not running (type desktop to start it)\n");
        return;
    }
    mutex_lock(&wm_lock);
    for (struct window *w = bottom; w; w = w->next) {
        kprintf("  %d  %s: at %d,%d, %d x %d pixels%s\n", w->id, w->title, w->x, w->y,
                w->content.width, w->content.height, w->next ? "" : " (on top)");
    }
    mutex_unlock(&wm_lock);
}

/* ---- The mouse --------------------------------------------------------------- */

static struct window *dragging;     /* the window whose title bar is held */
static struct window *mouse_owner;  /* a button went down in its drawing area: it gets
                                       the mouse until every button is up (step 56) */
static int drag_dx, drag_dy;        /* where in the frame it was grabbed  */
static uint8_t last_buttons;

static bool in_drawing_area(const struct window *w, int x, int y) {
    return x >= w->x + BORDER && y >= w->y + TITLE_H &&
           x < w->x + BORDER + w->content.width && y < w->y + TITLE_H + w->content.height;
}

static void handle_mouse(const struct mouse_event *e) {
    bool pressed = (e->buttons & MOUSE_LEFT) && !(last_buttons & MOUSE_LEFT);
    last_buttons = e->buttons;
    if (pressed) {
        struct window *w = window_at(e->x, e->y);
        if (w) {
            raise(w);                                       /* a click brings it to the front */
            int close_x = w->x + frame_width(w) - CLOSE_SIZE - 5;
            bool on_close = w->closable && e->x >= close_x && e->x < close_x + CLOSE_SIZE &&
                            e->y >= w->y + 4 && e->y < w->y + 4 + CLOSE_SIZE;
            if (on_close) {
                w->close_requested = true;
                if (w->ours) w->closed = true;
                send_close(w);                              /* step 56 */
            } else if (e->y < w->y + TITLE_H) {
                dragging = w;
                drag_dx = e->x - w->x;
                drag_dy = e->y - w->y;
            } else if (in_drawing_area(w, e->x, e->y)) {
                mouse_owner = w;
            }
        }
    } else if (!(e->buttons & MOUSE_LEFT)) {
        dragging = NULL;
    } else if (dragging) {
        int x = e->x - drag_dx, y = e->y - drag_dy;
        if (y < TOP_BAR) y = TOP_BAR;                       /* keep the title bar reachable */
        if (x != dragging->x || y != dragging->y) {
            damage_window(dragging);                        /* where it was ... */
            dragging->x = x;
            dragging->y = y;
            damage_window(dragging);                        /* ... and where it is now */
        }
    }

    /* Step 56: tell the program. While a button that went down in its
       window is held, that window gets every movement, even outside it,
       so a drag that leaves the window still ends there. Otherwise the
       top window gets movements over its drawing area. */
    struct window *to = mouse_owner;
    if (to == NULL) {
        struct window *top = top_window();
        if (top && in_drawing_area(top, e->x, e->y)) to = top;
    }
    if (to) {
        send_event(to, (struct window_event){ .type = EVENT_MOUSE, .x = e->x - to->x - BORDER,
                                              .y = e->y - to->y - TITLE_H, .buttons = e->buttons });
    }
    if (e->buttons == 0) mouse_owner = NULL;
    gfx_cursor(e->x, e->y, true);
}

/* ---- The compositor thread ----------------------------------------------------- */

/* One frame: tidy up, take input, and compose what changed. */
static void frame(void) {
    mutex_lock(&wm_lock);

    /* Free the windows that were closed since the last frame. */
    for (struct window **p = &bottom; *p; ) {
        struct window *w = *p;
        if (w->closed) {
            *p = w->next;
            damage_window(w);
            if (dragging == w) dragging = NULL;
            if (mouse_owner == w) mouse_owner = NULL;
            struct window *new_top = top_window();
            if (new_top) damage_window(new_top);            /* it changes colour */
            kfree(w->content.pixels);
            kfree(w);
        } else {
            p = &w->next;
        }
    }

    struct mouse_event e;
    while (mouse_poll(&e)) handle_mouse(&e);
    terminal_on_top = top_window() == terminal;

    int key;
    struct window *top = top_window();
    while (take_key(&key)) {
        send_event(top, (struct window_event){ .type = EVENT_KEY, .key = key });
    }

    /* The terminal's drawing area changes whenever the console draws. */
    terminal->drawn = console_changes();
    for (struct window *w = bottom; w; w = w->next) {
        uint64_t drawn = __atomic_load_n(&w->drawn, __ATOMIC_ACQUIRE);
        if (drawn != w->shown) {
            w->shown = drawn;
            add_damage(w->x + BORDER, w->y + TITLE_H, w->content.width, w->content.height);
        }
    }

    for (int i = 0; i < damage_count; i++) compose(damage[i]);
    damage_count = 0;
    mutex_unlock(&wm_lock);
}

/* The wallpaper, scaled to the screen, with a see-through bar on top. */
static void make_background(void) {
    struct canvas picture;
    if (bmp_load_file("/pictures/wallpaper.bmp", &picture) == NULL) {
        gfx_image(&background, 0, 0, background.width, background.height, &picture);
        kfree(picture.pixels);
    } else {
        for (int y = 0; y < background.height; y++) {         /* no wallpaper: a gradient */
            int t = y * 255 / background.height;
            gfx_fill(&background, 0, y, background.width, 1, RGB(20 + t / 4, 30 + t / 5, 70 + t / 3));
        }
    }
    gfx_fill_alpha(&background, 0, 0, background.width, TOP_BAR, RGB(0, 0, 0), 150);
    gfx_text(&background, 12, 10, "My OS", RGB(255, 255, 255), 1);
    gfx_text(&background, 120, 10,
             "Drag a window by its title bar. Click one to bring it to the front. "
             "Type desktop in the terminal to leave.",
             RGB(200, 200, 200), 1);
}

/* An example window drawn by a thread of its own: a clock. */
static void clock_main(void *arg) {
    struct window *w = arg;
    struct canvas *c = wm_canvas(w);
    int last_second = -1;
    while (!wm_close_requested(w)) {
        struct date_time t;
        rtc_read(&t);
        if (t.second != last_second) {
            last_second = t.second;
            char time[9] = "00:00:00", date[11] = "0000-00-00";
            time[0] += t.hour / 10;   time[1] += t.hour % 10;
            time[3] += t.minute / 10; time[4] += t.minute % 10;
            time[6] += t.second / 10; time[7] += t.second % 10;
            date[0] += t.year / 1000; date[1] += t.year / 100 % 10;
            date[2] += t.year / 10 % 10; date[3] += t.year % 10;
            date[5] += t.month / 10;  date[6] += t.month % 10;
            date[8] += t.day / 10;    date[9] += t.day % 10;
            gfx_fill(c, 0, 0, c->width, c->height, RGB(15, 23, 42));
            gfx_text(c, (c->width - gfx_text_width(time, 3)) / 2, 16, time, RGB(255, 255, 255), 3);
            gfx_text(c, (c->width - gfx_text_width(date, 1)) / 2, 58, date, RGB(148, 163, 184), 1);
            wm_show(w);
        }
        thread_sleep(100);
    }
    wm_close(w);
}

/* A window the desktop draws once and owns: a picture. */
static void open_picture(void) {
    struct canvas badge;
    if (bmp_load_file("/pictures/badge.bmp", &badge) != NULL) return;
    struct window *w = wm_open("Picture", 1030, 170, 160, 160);
    if (w) {
        struct canvas *c = wm_canvas(w);
        gfx_fill(c, 0, 0, c->width, c->height, RGB(241, 245, 249));
        gfx_image(c, 16, 16, badge.width, badge.height, &badge);
        w->ours = true;
        wm_show(w);
    }
    kfree(badge.pixels);
}

static void wm_main(void *arg) {
    (void)arg;
    make_background();
    terminal = wm_open("Terminal", 40, 60, 56 * 16, 20 * 16);   /* 56 x 20 characters */
    if (terminal == NULL) {                             /* no memory: give up */
        gfx_end();
        running = false;
        return;
    }
    terminal->closable = false;
    console_set_target(&terminal->content);
    keyboard_set_sink(key_sink);
    open_picture();
    struct window *clock = wm_open("Clock", 1030, 50, 220, 84);
    if (clock) thread_create("clock", clock_main, clock);
    /* New windows open on top. Put the terminal back there, so that
       what you type still goes to the shell. */
    mutex_lock(&wm_lock);
    raise(terminal);
    mutex_unlock(&wm_lock);
    int x, y;
    mouse_where(&x, &y);
    add_damage(0, 0, back->width, back->height);         /* the first frame: everything */
    gfx_cursor(x, y, true);

    for (;;) {
        if (stopping) {
            /* Ask every window but the terminal to close. Our own ones
               close at once; the others when their threads see it. */
            mutex_lock(&wm_lock);
            for (struct window *w = bottom; w; w = w->next) {
                if (w == terminal) continue;
                w->close_requested = true;
                if (w->ours) w->closed = true;
                send_close(w);              /* programs end when they read it (step 56) */
            }
            bool only_terminal = bottom == terminal && terminal->next == NULL;
            mutex_unlock(&wm_lock);
            if (only_terminal) break;
        }
        frame();
        thread_sleep(10);                               /* up to 100 frames a second */
    }

    keyboard_set_sink(NULL);
    console_set_target(NULL);                           /* before freeing its canvas */
    kfree(terminal->content.pixels);
    kfree(terminal);
    bottom = terminal = NULL;
    dragging = mouse_owner = NULL;
    gfx_end();
    running = false;
}

bool wm_start(void) {
    if (running) return false;
    back = gfx_begin();
    if (back == NULL) return false;
    if (background.pixels == NULL) {                   /* made the first time, then kept */
        background.pixels = kmalloc((size_t)back->width * back->height * 4);
        if (background.pixels == NULL) {
            gfx_end();
            return false;
        }
        background.width = back->width;
        background.height = back->height;
        background.pitch = back->width;
    }
    stopping = false;
    running = true;
    thread_create("wm", wm_main, NULL);
    return true;
}

void wm_stop(void) {
    stopping = true;
}

bool wm_running(void) {
    return running;
}
