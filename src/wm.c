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
#include "tsc.h"
#include "memory.h"
#include "menu.h"
#include "power.h"
#include "pmm.h"
#include "shm.h"

#define TITLE_H    24               /* the title bar, above the drawing area   */
#define BORDER     3                /* the frame on the other three sides      */
#define SHADOW     6                /* how far the shadow reaches right and down */
#define CLOSE_SIZE 16
#define BOX_GAP    5                /* between the title bar's boxes, and from the edge */
#define GRIP       14               /* the resize corner, bottom right (item 63) */
#define MIN_W      120              /* the smallest drawing area a resize gives */
#define MIN_H      48
#define MAX_W      1024             /* the biggest, for programs' windows      */
#define MAX_H      700
#define TOP_BAR    28               /* the bar along the top of the desktop    */
#define MENU_W     200              /* the start menu, and one of its lines    */
#define MENU_ROW   26
#define MENU_PAD   4
#define TASK_X     72               /* where the taskbar's buttons start       */
#define TASK_W     132              /* one button, and the gap after it         */
#define TASK_GAP   6

struct rect { int x, y, w, h; };

struct window {
    int id;
    char title[32];
    int x, y;                       /* the frame's top left corner, on the screen */
    struct canvas content;          /* the drawing area                          */
    uint64_t *frames;               /* item 62: a program's window keeps its pixels in
                                       these pages (contiguous), not in kmalloc   */
    uint64_t frame_count;
    struct mem_object *object;      /* ... and lends them out through this        */
    struct mutex content_mutex;     /* held while the pixels are copied into or swapped */
    volatile uint64_t drawn;        /* wm_show adds one                          */
    uint64_t shown;                 /* `drawn` when we last put it on the screen */
    struct lock part_lock;          /* guards `part`: what wm_show_part reported  */
    struct rect part;               /* changed since the last frame (w 0: nothing) */
    volatile bool close_requested;  /* its close box was clicked                 */
    volatile bool closed;           /* wm_close: take it away and free it        */
    bool closable;                  /* has a close box (the terminal has not)    */
    bool ours;                      /* the desktop itself drew it: close it at once */
    bool resizable;                 /* has a resize corner (item 63)             */
    bool minimised;                 /* only its taskbar button shows             */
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
                                       on top                                     */
static struct window *terminal;     /* where the shell is                         */
static struct window *focus;        /* the top window that is not minimised: it gets
                                       the keys (item 63)                         */
static struct canvas *back;         /* gfx's back buffer                          */
static struct canvas background;    /* wallpaper and top bar, made once           */
static volatile bool running, stopping;
static bool terminal_shown;         /* wm_start: open the terminal, or minimise it */
static int next_id = 1;

static int frame_width(const struct window *w)  { return w->content.width + 2 * BORDER; }
static int frame_height(const struct window *w) { return w->content.height + TITLE_H + BORDER; }

/* ---- Counters for gfx stats (item 61) ------------------------------------------ */

static struct {
    uint64_t frames, rects, pixels, covered, tsc, max_tsc;   /* since the desktop started */
    uint64_t second_start, second_frames, second_rects, second_pixels, second_tsc, second_max;
    uint64_t last_frames, last_rects, last_pixels, last_tsc, last_max;   /* the last whole second */
} stats;

/* ---- Damage: the parts of the screen to compose again ---------------------- */

#define MAX_DAMAGE 32
static struct rect damage[MAX_DAMAGE];
static int damage_count;

static struct rect union_of(struct rect a, struct rect b) {
    int x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
    int x1 = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w;
    int y1 = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
    return (struct rect){ x0, y0, x1 - x0, y1 - y0 };
}

/* Cut a rectangle to the screen. False if nothing is left. */
static bool clip_rect(int *x, int *y, int *w, int *h) {
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > back->width)  *w = back->width - *x;
    if (*y + *h > back->height) *h = back->height - *y;
    return *w > 0 && *h > 0;
}

static int64_t area(struct rect r) { return (int64_t)r.w * r.h; }

static bool overlaps(struct rect a, struct rect b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

static bool contains(struct rect outer, struct rect inner) {
    return inner.x >= outer.x && inner.y >= outer.y &&
           inner.x + inner.w <= outer.x + outer.w && inner.y + inner.h <= outer.y + outer.h;
}

/* Add a rectangle to compose again. Rectangles that overlap are joined
   when their union costs little more than the two (so a window moving a
   few pixels is one rectangle, but two far corners stay two); when the
   list is full, the two whose union adds least are joined. */
static void add_damage(int x, int y, int w, int h) {
    if (back == NULL) return;
    if (!clip_rect(&x, &y, &w, &h)) return;
    struct rect r = { x, y, w, h };
    for (int i = 0; i < damage_count; i++) {
        if (contains(damage[i], r)) return;
        struct rect u = union_of(damage[i], r);
        if (contains(r, damage[i]) || (overlaps(damage[i], r) && area(u) <= area(damage[i]) + area(r))) {
            r = u;                                  /* take it out, and add the union */
            damage[i] = damage[--damage_count];
            i = -1;                                 /* the union may now meet others */
        }
    }
    if (damage_count == MAX_DAMAGE) {
        int best_i = 0, best_j = 1;
        int64_t best = INT64_MAX;
        for (int i = 0; i < damage_count; i++) {
            for (int j = i + 1; j < damage_count; j++) {
                int64_t extra = area(union_of(damage[i], damage[j])) - area(damage[i]) - area(damage[j]);
                if (extra < best) { best = extra; best_i = i; best_j = j; }
            }
        }
        damage[best_i] = union_of(damage[best_i], damage[best_j]);
        damage[best_j] = damage[--damage_count];
    }
    damage[damage_count++] = r;
}

static void damage_window(const struct window *w) {
    add_damage(w->x, w->y, frame_width(w) + SHADOW, frame_height(w) + SHADOW);
}

static void damage_bar(void) {
    if (back) add_damage(0, 0, back->width, TOP_BAR);
}

/* ---- Keys: the keyboard interrupt hands us keys for other windows ---------- */

#define KEY_QUEUE 64
static int keys[KEY_QUEUE];
static uint32_t keys_head, keys_tail;
static struct lock keys_lock;       /* a spinlock: the interrupt handler takes it */
static volatile bool terminal_focused = true;

static volatile bool menu_open;     /* the start menu shows, and has the keys */

/* Runs in the keyboard interrupt, so it must not sleep or take wm_lock.
   It only looks at two flags, and queues the key for the compositor. */
static bool key_sink(int key) {
    if (terminal_focused && !menu_open && key != KEY_MENU) return false;   /* the shell reads it, as before */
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

/* ---- Composing: wallpaper, taskbar, then windows from the bottom up --------- */

static struct rect frame_rect(const struct window *w) {
    return (struct rect){ w->x, w->y, frame_width(w), frame_height(w) };
}

static struct rect content_rect(const struct window *w) {
    return (struct rect){ w->x + BORDER, w->y + TITLE_H, w->content.width, w->content.height };
}

/* The title bar's boxes: close at the right end (if it has one), and
   minimise left of it. */
static struct rect close_box(const struct window *w) {
    return (struct rect){ w->x + frame_width(w) - CLOSE_SIZE - BOX_GAP, w->y + 4, CLOSE_SIZE, CLOSE_SIZE };
}

static struct rect minimise_box(const struct window *w) {
    struct rect r = close_box(w);
    if (w->closable) r.x -= CLOSE_SIZE + BOX_GAP;
    return r;
}

static struct rect grip_rect(const struct window *w) {
    return (struct rect){ w->x + frame_width(w) - GRIP, w->y + frame_height(w) - GRIP, GRIP, GRIP };
}

static bool inside(struct rect r, int x, int y) {
    return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

/* The resize outline, while a corner is being dragged (w 0: none). */
static struct rect outline;

static void draw_window(struct canvas *on, const struct window *w, int ox, int oy) {
    int x = w->x - ox, y = w->y - oy, fw = frame_width(w), fh = frame_height(w);
    gfx_fill_alpha(on, x + SHADOW, y + SHADOW, fw, fh, RGB(0, 0, 0), 90);
    gfx_fill(on, x, y, fw, fh, w == focus ? RGB(37, 99, 235) : RGB(71, 85, 105));
    struct canvas title = gfx_part(on, x, y, minimise_box(w).x - ox - BOX_GAP - x, TITLE_H);
    if (title.width > 0) gfx_text(&title, 10 - (x < 0 ? x : 0), 4 - (y < 0 ? y : 0), w->title, RGB(255, 255, 255), 1);
    if (w->closable) {
        struct rect b = close_box(w);
        int cx = b.x - ox, cy = b.y - oy;
        gfx_fill(on, cx, cy, CLOSE_SIZE, CLOSE_SIZE, RGB(239, 68, 68));
        gfx_line(on, cx + 4, cy + 4, cx + 11, cy + 11, RGB(255, 255, 255));
        gfx_line(on, cx + 11, cy + 4, cx + 4, cy + 11, RGB(255, 255, 255));
    }
    struct rect m = minimise_box(w);
    gfx_fill(on, m.x - ox, m.y - oy, CLOSE_SIZE, CLOSE_SIZE, RGB(100, 116, 139));
    gfx_fill(on, m.x - ox + 4, m.y - oy + 11, 8, 2, RGB(255, 255, 255));
    gfx_blit(on, x + BORDER, y + TITLE_H, &w->content);
}

/* The resize corner: three short diagonal lines over the drawing area's
   bottom right corner. */
static void draw_grip(struct canvas *on, const struct window *w, int ox, int oy) {
    struct rect g = grip_rect(w);
    int x1 = g.x + GRIP - 2 - ox, y1 = g.y + GRIP - 2 - oy;
    for (int i = 3; i <= 11; i += 4) {
        gfx_line(on, x1 - i, y1, x1, y1 - i, RGB(30, 41, 59));
        gfx_line(on, x1 - i + 1, y1, x1, y1 - i + 1, RGB(203, 213, 225));
    }
}

/* The taskbar (item 63): a button for each window, in the order they
   were opened, on the top bar. Minimised windows are only here. */
#define MAX_TASKS 16
static int tasks(struct window **out) {
    int n = 0;
    for (struct window *w = bottom; w && n < MAX_TASKS; w = w->next) out[n++] = w;
    for (int i = 1; i < n; i++) {                     /* by number: the order they opened */
        for (int j = i; j > 0 && out[j - 1]->id > out[j]->id; j--) {
            struct window *t = out[j]; out[j] = out[j - 1]; out[j - 1] = t;
        }
    }
    return n;
}

static struct rect task_button(int i) {
    return (struct rect){ TASK_X + i * (TASK_W + TASK_GAP), 4, TASK_W, TOP_BAR - 8 };
}

/* ---- The start menu ------------------------------------------------------------
   The inos button on the top bar, or the Windows key, opens it. menu.c
   says what is in it. Guarded by wm_lock, but for menu_open's readers. */
static struct menu_item menu_items[MENU_MAX_ITEMS];
static int menu_count;
static int menu_at = -1;            /* the line under the pointer or the arrow keys; -1: none */

static const struct rect menu_button = { 4, 4, TASK_X - TASK_GAP - 4, TOP_BAR - 8 };

static struct rect menu_rect(void) {
    return (struct rect){ menu_button.x, TOP_BAR, MENU_W, menu_count * MENU_ROW + 2 * MENU_PAD };
}

static struct rect menu_line(int i) {
    struct rect m = menu_rect();
    return (struct rect){ m.x + MENU_PAD, m.y + MENU_PAD + i * MENU_ROW, m.w - 2 * MENU_PAD, MENU_ROW };
}

static void draw_menu(struct canvas *on, int ox, int oy) {
    struct rect m = menu_rect();
    gfx_fill(on, m.x - ox, m.y - oy, m.w, m.h, RGB(71, 85, 105));
    gfx_fill(on, m.x - ox + 1, m.y - oy + 1, m.w - 2, m.h - 2, RGB(15, 23, 42));
    for (int i = 0; i < menu_count; i++) {
        struct rect l = menu_line(i);
        if (i == menu_at) gfx_fill(on, l.x - ox, l.y - oy, l.w, l.h, RGB(37, 99, 235));
        if (menu_items[i].new_group) gfx_fill(on, l.x - ox, l.y - oy, l.w, 1, RGB(71, 85, 105));
        gfx_text(on, l.x - ox + 10, l.y - oy + (MENU_ROW - GFX_TEXT_H) / 2, menu_items[i].label,
                 RGB(255, 255, 255), 1);
    }
}

static void show_menu(bool open) {
    if (menu_open == open) return;
    menu_open = open;
    menu_at = -1;
    struct rect m = menu_rect();
    add_damage(m.x, m.y, m.w, m.h);
    damage_bar();                                     /* its button changes colour */
}

static void menu_select(int i) {
    if (i == menu_at) return;
    struct rect m = menu_rect();
    menu_at = i;
    add_damage(m.x, m.y, m.w, m.h);
}

static void draw_taskbar(struct canvas *on, int ox, int oy) {
    struct rect m = menu_button;
    gfx_fill(on, m.x - ox, m.y - oy, m.w, m.h, menu_open ? RGB(37, 99, 235) : RGB(51, 65, 85));
    gfx_text(on, m.x - ox + (m.w - gfx_text_width("inos", 1)) / 2, m.y - oy + 2, "inos", RGB(255, 255, 255), 1);
    struct window *list[MAX_TASKS];
    int n = tasks(list);
    for (int i = 0; i < n; i++) {
        struct rect b = task_button(i);
        uint32_t colour = list[i] == focus ? RGB(37, 99, 235)
                        : list[i]->minimised ? RGB(30, 41, 59) : RGB(71, 85, 105);
        gfx_fill(on, b.x - ox, b.y - oy, b.w, b.h, colour);
        struct canvas label = gfx_part(on, b.x - ox + 6, b.y - oy + 2, b.w - 12, b.h - 2);
        if (label.width > 0) {
            int lx = b.x - ox + 6 < 0 ? -(b.x - ox + 6) : 0, ly = b.y - oy + 2 < 0 ? -(b.y - oy + 2) : 0;
            gfx_text(&label, -lx, -ly, list[i]->title,
                     list[i]->minimised ? RGB(148, 163, 184) : RGB(255, 255, 255), 1);
        }
    }
}

/* Build the rectangle r again in the back buffer, and show it. Everything
   is drawn on `view`, a part of the back buffer that is exactly r, so
   nothing can spill outside it. Windows wholly below another window's
   drawing area that covers r are skipped, and so is the wallpaper: a
   program redrawing its own window costs one copy. */
static void compose(struct rect r) {
    struct canvas view = gfx_part(back, r.x, r.y, r.w, r.h);
    if (view.width == 0) return;
    size_t offset = (size_t)(view.pixels - back->pixels);      /* where the part starts */
    int x = (int)(offset % (size_t)back->pitch), y = (int)(offset / (size_t)back->pitch);
    r = (struct rect){ x, y, view.width, view.height };

    struct window *start = NULL;                    /* the top window covering all of r */
    for (struct window *w = bottom; w; w = w->next) {
        if (!w->minimised && contains(content_rect(w), r)) start = w;
    }
    if (start) {
        stats.covered++;
        struct canvas part = gfx_part(&start->content, x - start->x - BORDER, y - start->y - TITLE_H,
                                      r.w, r.h);
        gfx_blit(&view, 0, 0, &part);
    } else {
        struct canvas wallpaper = gfx_part(&background, x, y, view.width, view.height);
        gfx_blit(&view, 0, 0, &wallpaper);
        if (y < TOP_BAR) draw_taskbar(&view, x, y);
    }
    for (struct window *w = start ? start->next : bottom; w; w = w->next) {
        if (w->minimised) continue;
        struct rect f = frame_rect(w);
        f.w += SHADOW;
        f.h += SHADOW;
        if (overlaps(f, r)) draw_window(&view, w, x, y);
    }
    for (struct window *w = start ? start : bottom; w; w = w->next) {
        if (!w->minimised && w->resizable && overlaps(grip_rect(w), r)) draw_grip(&view, w, x, y);
    }
    if (outline.w > 0 && overlaps(outline, r)) {
        struct rect o = outline;
        for (int i = 0; i < 2; i++) {               /* two pixels wide: white inside black */
            uint32_t colour = i ? RGB(255, 255, 255) : RGB(0, 0, 0);
            int ix = o.x + i - x, iy = o.y + i - y, iw = o.w - 2 * i, ih = o.h - 2 * i;
            gfx_fill(&view, ix, iy, iw, 1, colour);
            gfx_fill(&view, ix, iy + ih - 1, iw, 1, colour);
            gfx_fill(&view, ix, iy, 1, ih, colour);
            gfx_fill(&view, ix + iw - 1, iy, 1, ih, colour);
        }
    }
    if (menu_open && overlaps(menu_rect(), r)) draw_menu(&view, x, y);
    gfx_present(x, y, view.width, view.height);
    stats.rects++;
    stats.second_rects++;
    stats.pixels += (uint64_t)area(r);
    stats.second_pixels += (uint64_t)area(r);
}

static void damage_outline(void) {
    if (outline.w == 0) return;
    struct rect o = outline;
    add_damage(o.x, o.y, o.w, 2);                   /* only its four edges */
    add_damage(o.x, o.y + o.h - 2, o.w, 2);
    add_damage(o.x, o.y, 2, o.h);
    add_damage(o.x + o.w - 2, o.y, 2, o.h);
}

/* ---- Windows ----------------------------------------------------------------- */

static void update_focus(void);

static struct window *top_window(void) {
    struct window *w = bottom;
    while (w && w->next) w = w->next;
    return w;
}

/* The top window that is not minimised: the one with the keys. */
static struct window *top_visible(void) {
    struct window *hit = NULL;
    for (struct window *w = bottom; w; w = w->next) if (!w->minimised) hit = w;
    return hit;
}

static struct window *find(int id) {
    for (struct window *w = bottom; w; w = w->next) if (w->id == id) return w;
    return NULL;
}

/* Move w to the top of the pile. */
static void raise_window(struct window *w) {
    struct window *old_top = top_window();
    if (old_top == w) return;
    struct window **p = &bottom;
    while (*p != w) p = &(*p)->next;
    *p = w->next;                   /* take it out ... */
    w->next = NULL;
    old_top->next = w;              /* ... and put it after the old top */
    damage_window(w);               /* it may have been partly hidden */
    update_focus();
}

/* The top-most window whose frame contains (x, y), or NULL. */
static struct window *window_at(int x, int y) {
    struct window *hit = NULL;
    for (struct window *w = bottom; w; w = w->next) {
        if (!w->minimised && inside(frame_rect(w), x, y)) hit = w;
    }
    return hit;
}

static void set_minimised(struct window *w, bool minimised) {
    if (w->minimised == minimised) return;
    damage_window(w);
    w->minimised = minimised;
    damage_bar();
    update_focus();
}

/* Pixels for a drawing area. A program's window gets whole contiguous
   pages, so they can be mapped (item 62); the desktop's own windows use
   the heap. White to start with. */
static bool new_content(struct window *w, int width, int height, bool shared) {
    size_t bytes = (size_t)width * height * 4;
    uint32_t *pixels;
    uint64_t *frames = NULL, count = 0;
    if (shared) {
        count = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
        frames = kmalloc(count * sizeof(uint64_t));
        uint64_t phys = frames ? pmm_alloc_contiguous(count, 0) : 0;
        if (phys == 0) {
            kfree(frames);
            return false;
        }
        for (uint64_t i = 0; i < count; i++) frames[i] = phys + i * PAGE_SIZE;
        pixels = phys_to_virt(phys);
        memset((uint8_t *)pixels + bytes, 0, count * PAGE_SIZE - bytes);   /* nothing old shows */
    } else {
        pixels = kmalloc(bytes);
        if (pixels == NULL) return false;
    }
    w->content = (struct canvas){ pixels, width, height, width };
    w->frames = frames;
    w->frame_count = count;
    gfx_fill(&w->content, 0, 0, width, height, RGB(255, 255, 255));
    return true;
}

/* Let go of pixels from new_content. Pages someone still maps stay. */
static void free_content(uint32_t *pixels, uint64_t *frames, uint64_t count) {
    if (frames) {
        for (uint64_t i = 0; i < count; i++) pmm_page_put(frames[i]);
        kfree(frames);
    } else {
        kfree(pixels);
    }
}

static struct window *open_window(const char *title, int x, int y, int width, int height, bool shared) {
    if (!running || width <= 0 || height <= 0 || width > 4096 || height > 4096) return NULL;
    struct window *w = kmalloc(sizeof(*w));
    if (w == NULL) return NULL;
    memset(w, 0, sizeof(*w));
    if (!new_content(w, width, height, shared)) {
        kfree(w);
        return NULL;
    }
    if (shared) {
        w->object = mem_object_for_frames(w->frames, w->frame_count);
        if (w->object == NULL) {
            free_content(w->content.pixels, w->frames, w->frame_count);
            kfree(w);
            return NULL;
        }
    }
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
    /* Keep it on the screen where it fits: a tall window placed low
       moves up, a wide one placed far right moves left. */
    if (y + height + TITLE_H + BORDER > back->height) y = back->height - height - TITLE_H - BORDER;
    if (x + width + 2 * BORDER > back->width) x = back->width - width - 2 * BORDER;
    w->x = x < 0 ? 0 : x;
    w->y = y < TOP_BAR ? TOP_BAR : y;
    w->closable = true;

    mutex_lock(&wm_lock);
    w->id = next_id++;
    struct window *old_top = top_window();
    if (old_top) old_top->next = w;  /* a new window opens on top */
    else bottom = w;
    damage_window(w);
    damage_bar();
    update_focus();
    mutex_unlock(&wm_lock);
    return w;
}

struct window *wm_open(const char *title, int x, int y, int width, int height) {
    return open_window(title, x, y, width, height, false);
}

struct window *wm_open_shared(const char *title, int width, int height, unsigned flags) {
    if (flags & ~(unsigned)WINDOW_RESIZABLE) return NULL;
    struct window *w = open_window(title, -1, -1, width, height, true);
    if (w) w->resizable = flags & WINDOW_RESIZABLE;
    return w;
}

struct mem_object *wm_object(struct window *w) {
    mutex_lock(&w->content_mutex);
    struct mem_object *obj = w->object;
    if (obj) mem_object_get(obj);
    mutex_unlock(&w->content_mutex);
    return obj;
}

void wm_lock_content(struct window *w) {
    mutex_lock(&w->content_mutex);
}

void wm_unlock_content(struct window *w) {
    mutex_unlock(&w->content_mutex);
}

struct canvas *wm_canvas(struct window *w) {
    return &w->content;
}

void wm_show(struct window *w) {
    __atomic_add_fetch(&w->drawn, 1, __ATOMIC_RELEASE);
}

void wm_show_part(struct window *w, int x, int y, int width, int height) {
    lock_acquire(&w->part_lock);
    struct rect r = { x, y, width, height };
    w->part = w->part.w > 0 ? union_of(w->part, r) : r;
    lock_release(&w->part_lock);
}

/* Swap in a new drawing area of width x height (with wm_lock held, and
   for a program's window its content_mutex too). */
static bool replace_content(struct window *w, int width, int height) {
    struct canvas old = w->content;
    uint64_t *old_frames = w->frames, old_count = w->frame_count;
    if (!new_content(w, width, height, old_frames != NULL)) return false;
    struct mem_object *object = NULL;
    if (old_frames) {
        object = mem_object_for_frames(w->frames, w->frame_count);
        if (object == NULL) {
            free_content(w->content.pixels, w->frames, w->frame_count);
            w->content = old;
            w->frames = old_frames;
            w->frame_count = old_count;
            return false;
        }
    }
    struct canvas copy = gfx_part(&old, 0, 0, width, height);
    gfx_blit(&w->content, 0, 0, &copy);             /* what fits of the old picture */
    add_damage(w->x, w->y, old.width + 2 * BORDER + SHADOW, old.height + TITLE_H + BORDER + SHADOW);
    damage_window(w);                               /* where it was, and where it is now */
    if (w == terminal) console_set_target(&w->content);   /* before the old pixels go */
    if (old_frames) {
        mem_object_put(w->object);                  /* mappings keep the old pages */
        w->object = object;
    }
    free_content(old.pixels, old_frames, old_count);
    return true;
}

bool wm_resize_content(struct window *w, int width, int height) {
    if (width < 1 || height < 1 || width > MAX_W || height > MAX_H) return false;
    mutex_lock(&w->content_mutex);
    mutex_lock(&wm_lock);
    bool ok = w->frames != NULL && replace_content(w, width, height);
    mutex_unlock(&wm_lock);
    mutex_unlock(&w->content_mutex);
    return ok;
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
        kprintf("  %d  %s: at %d,%d, %d x %d pixels%s%s%s%s\n", w->id, w->title, w->x, w->y,
                w->content.width, w->content.height, w->frames ? ", shared" : "",
                w->resizable ? ", resizable" : "", w->minimised ? ", minimised" : "",
                w == focus ? " (focus)" : "");
    }
    mutex_unlock(&wm_lock);
}

/* ---- Window management (item 63) ---------------------------------------------- */

/* Resize w's drawing area to width x height (wm_lock held): the terminal
   at once, a program's window by asking the program. */
static bool request_resize(struct window *w, int width, int height) {
    int max_w = w == terminal ? back->width - 2 * BORDER : MAX_W;
    int max_h = w == terminal ? back->height - TOP_BAR - TITLE_H - BORDER : MAX_H;
    if (width < MIN_W) width = MIN_W;
    if (height < MIN_H) height = MIN_H;
    if (width > max_w) width = max_w;
    if (height > max_h) height = max_h;
    if (w == terminal) return replace_content(w, width, height);
    if (!w->resizable || w->ours) return false;
    send_event(w, (struct window_event){ .type = EVENT_RESIZE, .x = width, .y = height });
    return true;
}

int wm_find(const char *title) {
    if (!running) return 0;
    mutex_lock(&wm_lock);
    int id = 0;
    for (struct window *w = bottom; w; w = w->next) if (strcmp(w->title, title) == 0) id = w->id;
    mutex_unlock(&wm_lock);
    return id;
}

bool wm_minimise(int id, bool minimise) {
    if (!running) return false;
    mutex_lock(&wm_lock);
    struct window *w = find(id);
    if (w) {
        set_minimised(w, minimise);
        if (!minimise) raise_window(w);
    }
    mutex_unlock(&wm_lock);
    return w != NULL;
}

bool wm_raise(int id) {
    if (!running) return false;
    mutex_lock(&wm_lock);
    struct window *w = find(id);
    if (w) {
        set_minimised(w, false);
        raise_window(w);
    }
    mutex_unlock(&wm_lock);
    return w != NULL;
}

bool wm_move(int id, int x, int y) {
    if (!running) return false;
    mutex_lock(&wm_lock);
    struct window *w = find(id);
    if (w) {
        damage_window(w);
        w->x = x;
        w->y = y < TOP_BAR ? TOP_BAR : y;
        damage_window(w);
    }
    mutex_unlock(&wm_lock);
    return w != NULL;
}

bool wm_resize(int id, int width, int height) {
    if (!running) return false;
    mutex_lock(&wm_lock);
    struct window *w = find(id);
    bool ok = w != NULL && request_resize(w, width, height);
    mutex_unlock(&wm_lock);
    return ok;
}

/* ---- The mouse --------------------------------------------------------------- */

static struct window *dragging;     /* the window whose title bar is held */
static struct window *sizing;       /* the window whose resize corner is held */
static struct window *mouse_owner;  /* a button went down in its drawing area: it gets
                                       the mouse until every button is up (step 56) */
static int drag_dx, drag_dy;        /* where in the frame it was grabbed  */
static uint8_t last_buttons;

static bool in_drawing_area(const struct window *w, int x, int y) {
    return inside(content_rect(w), x, y);
}

/* A click on the top bar: a taskbar button restores a minimised window,
   minimises the window with the keys, and brings any other to the front. */
static void click_taskbar(int x, int y) {
    struct window *list[MAX_TASKS];
    int n = tasks(list);
    for (int i = 0; i < n; i++) {
        if (!inside(task_button(i), x, y)) continue;
        struct window *w = list[i];
        if (w->minimised) {
            set_minimised(w, false);
            raise_window(w);
        } else if (w == focus) {
            set_minimised(w, true);
        } else {
            raise_window(w);
        }
        return;
    }
}

/* The menu's entries that may wait for the disk, or for wm_lock: in a
   thread of their own, so the desktop goes on meanwhile. */
static void show_window(const char *title) {
    int id = wm_find(title);
    wm_minimise(id, false);
    wm_raise(id);
}

static bool open_clock(void);

static void menu_worker(void *arg) {
    struct menu_item *item = arg;
    bool ok = true;
    switch (item->action) {
    case MENU_PROGRAM:
        ok = menu_start_program(item);
        break;
    case MENU_CLOCK:
        if (wm_find("Clock")) show_window("Clock");
        else ok = open_clock();
        break;
    case MENU_RESTART:
        power_reboot();
    case MENU_SHUT_DOWN:
        power_off();
        kprintf_error("desktop: ACPI did not switch the machine off\n");
        ok = false;
        break;
    default:
        break;                                              /* menu_choose did it */
    }
    if (!ok) show_window("Terminal");                       /* it says what went wrong */
    kfree(item);
}

static void menu_choose(int i) {
    show_menu(false);
    if (i < 0 || i >= menu_count) return;
    if (menu_items[i].action == MENU_TERMINAL) {
        set_minimised(terminal, false);
        raise_window(terminal);
    } else if (menu_items[i].action == MENU_TEXT_CONSOLE) {
        wm_stop();
    } else {
        struct menu_item *item = kmalloc(sizeof(*item));    /* the worker frees it */
        if (item == NULL) return;
        *item = menu_items[i];
        if (thread_create("menu", menu_worker, item) < 0) kfree(item);
    }
}

/* A key while the menu shows, or the one that opens it. */
static void menu_key(int key) {
    if (key == KEY_MENU) show_menu(!menu_open);
    else if (key == 27) show_menu(false);                   /* Esc */
    else if (key == KEY_DOWN) menu_select((menu_at + 1) % menu_count);
    else if (key == KEY_UP) menu_select(menu_at <= 0 ? menu_count - 1 : menu_at - 1);
    else if (key == '\n' && menu_at >= 0) menu_choose(menu_at);
}

/* The menu's share of the mouse. True if the event was for the menu, and
   no window may see it. */
static bool menu_mouse(const struct mouse_event *e, bool pressed) {
    static bool held;               /* a press the menu took: it keeps the mouse until let go */
    if (held) {
        if (e->buttons == 0) held = false;
        return true;
    }
    if (dragging || sizing || mouse_owner) return false;    /* a window has the mouse */
    if (pressed && inside(menu_button, e->x, e->y) && window_at(e->x, e->y) == NULL) {
        show_menu(!menu_open);
        held = true;
        return true;
    }
    if (!menu_open) return false;
    int line = -1;
    for (int i = 0; i < menu_count; i++) if (inside(menu_line(i), e->x, e->y)) line = i;
    if (inside(menu_rect(), e->x, e->y)) {
        menu_select(line);
        if (pressed && line >= 0) {
            menu_choose(line);
            held = true;
        }
        return true;
    }
    if (pressed) show_menu(false);                          /* a click elsewhere closes it, */
    return false;                                           /* and does what it always does */
}

static void handle_mouse(const struct mouse_event *e) {
    bool pressed = (e->buttons & MOUSE_LEFT) && !(last_buttons & MOUSE_LEFT);
    last_buttons = e->buttons;
    if (menu_mouse(e, pressed)) {
        gfx_cursor(e->x, e->y, true);
        return;
    }
    if (pressed) {
        struct window *w = window_at(e->x, e->y);
        if (w) {
            raise_window(w);                                /* a click brings it to the front */
            if (w->closable && inside(close_box(w), e->x, e->y)) {
                w->close_requested = true;
                if (w->ours) w->closed = true;
                send_close(w);                              /* step 56 */
            } else if (inside(minimise_box(w), e->x, e->y)) {
                set_minimised(w, true);
            } else if (w->resizable && inside(grip_rect(w), e->x, e->y)) {
                sizing = w;
                outline = frame_rect(w);
                drag_dx = w->x + frame_width(w) - e->x;     /* from the pointer to the corner */
                drag_dy = w->y + frame_height(w) - e->y;
                damage_outline();
            } else if (e->y < w->y + TITLE_H) {
                dragging = w;
                drag_dx = e->x - w->x;
                drag_dy = e->y - w->y;
            } else if (in_drawing_area(w, e->x, e->y)) {
                mouse_owner = w;
            }
        } else if (e->y < TOP_BAR) {
            click_taskbar(e->x, e->y);
        }
    } else if (!(e->buttons & MOUSE_LEFT)) {
        dragging = NULL;
        if (sizing) {                                       /* let go: resize to the outline */
            damage_outline();
            request_resize(sizing, outline.w - 2 * BORDER, outline.h - TITLE_H - BORDER);
            outline.w = 0;
            sizing = NULL;
        }
    } else if (dragging) {
        int x = e->x - drag_dx, y = e->y - drag_dy;
        if (y < TOP_BAR) y = TOP_BAR;                       /* keep the title bar reachable */
        if (x != dragging->x || y != dragging->y) {
            damage_window(dragging);                        /* where it was ... */
            dragging->x = x;
            dragging->y = y;
            damage_window(dragging);                        /* ... and where it is now */
        }
    } else if (sizing) {
        int fw = e->x + drag_dx - sizing->x, fh = e->y + drag_dy - sizing->y;
        if (fw < MIN_W + 2 * BORDER) fw = MIN_W + 2 * BORDER;
        if (fh < MIN_H + TITLE_H + BORDER) fh = MIN_H + TITLE_H + BORDER;
        if (fw != outline.w || fh != outline.h) {
            damage_outline();                               /* where it was ... */
            outline.w = fw;
            outline.h = fh;
            damage_outline();                               /* ... and where it is now */
        }
    }

    /* Step 56: tell the program. While a button that went down in its
       window is held, that window gets every movement, even outside it,
       so a drag that leaves the window still ends there. Otherwise the
       window with the keys gets movements over its drawing area. */
    struct window *to = mouse_owner;
    if (to == NULL && focus && window_at(e->x, e->y) == focus && in_drawing_area(focus, e->x, e->y)) to = focus;
    if (to) {
        send_event(to, (struct window_event){ .type = EVENT_MOUSE, .x = e->x - to->x - BORDER,
                                              .y = e->y - to->y - TITLE_H, .buttons = e->buttons });
    }
    if (e->buttons == 0) mouse_owner = NULL;
    gfx_cursor(e->x, e->y, true);
}

/* ---- The compositor thread ----------------------------------------------------- */

/* A window's frame changes colour: its title bar and three borders,
   not the drawing area inside. */
static void damage_frame(const struct window *w) {
    int fw = frame_width(w), fh = frame_height(w);
    add_damage(w->x, w->y, fw, TITLE_H);
    add_damage(w->x, w->y + TITLE_H, BORDER, fh - TITLE_H);
    add_damage(w->x + fw - BORDER, w->y + TITLE_H, BORDER, fh - TITLE_H);
    add_damage(w->x, w->y + fh - BORDER, fw, BORDER);
}

/* The window with the keys changed: both frames and the taskbar change
   colour, and the programs are told (item 63). */
static void update_focus(void) {
    struct window *now = top_visible();
    if (now == focus) return;
    if (focus) {
        damage_frame(focus);
        send_event(focus, (struct window_event){ .type = EVENT_FOCUS, .key = 0 });
    }
    if (now) {
        damage_frame(now);
        send_event(now, (struct window_event){ .type = EVENT_FOCUS, .key = 1 });
    }
    focus = now;
    terminal_focused = focus == terminal;
    damage_bar();
}

/* One frame: tidy up, take input, and compose what changed. */
static void frame(void) {
    mutex_lock(&wm_lock);

    /* Free the windows that were closed since the last frame. */
    for (struct window **p = &bottom; *p; ) {
        struct window *w = *p;
        if (w->closed) {
            *p = w->next;
            if (!w->minimised) damage_window(w);
            damage_bar();
            if (dragging == w) dragging = NULL;
            if (mouse_owner == w) mouse_owner = NULL;
            if (sizing == w) {
                damage_outline();
                outline.w = 0;
                sizing = NULL;
            }
            if (focus == w) focus = NULL;
            mem_object_put(w->object);
            free_content(w->content.pixels, w->frames, w->frame_count);
            kfree(w);
        } else {
            p = &w->next;
        }
    }

    struct mouse_event e;
    while (mouse_poll(&e)) handle_mouse(&e);
    update_focus();

    int key;
    while (take_key(&key)) {
        if (key == KEY_MENU || menu_open) menu_key(key);
        else if (focus) send_event(focus, (struct window_event){ .type = EVENT_KEY, .key = key });
    }

    /* The terminal's drawing area changes whenever the console draws. */
    terminal->drawn = console_changes();
    for (struct window *w = bottom; w; w = w->next) {
        uint64_t drawn = __atomic_load_n(&w->drawn, __ATOMIC_ACQUIRE);
        lock_acquire(&w->part_lock);
        struct rect part = w->part;
        w->part.w = 0;
        lock_release(&w->part_lock);
        if (w->minimised) {
            w->shown = drawn;
            continue;
        }
        if (drawn != w->shown) {
            w->shown = drawn;
            add_damage(w->x + BORDER, w->y + TITLE_H, w->content.width, w->content.height);
        } else if (part.w > 0) {                    /* item 62: only the part that changed */
            int px = part.x, py = part.y, pw = part.w, ph = part.h;
            struct canvas cut = gfx_part(&w->content, px, py, pw, ph);
            if (cut.width > 0) {
                size_t at = (size_t)(cut.pixels - w->content.pixels);
                add_damage(w->x + BORDER + (int)(at % (size_t)w->content.pitch),
                           w->y + TITLE_H + (int)(at / (size_t)w->content.pitch), cut.width, cut.height);
            }
        }
    }

    if (damage_count > 0) {
        uint64_t start = tsc_now();
        for (int i = 0; i < damage_count; i++) compose(damage[i]);
        damage_count = 0;
        uint64_t took = tsc_now() - start;
        stats.frames++;
        stats.second_frames++;
        stats.tsc += took;
        stats.second_tsc += took;
        if (took > stats.max_tsc) stats.max_tsc = took;
        if (took > stats.second_max) stats.second_max = took;
    }
    uint64_t now = tsc_now();
    if (now - stats.second_start >= tsc_per_ms * 1000) {
        stats.last_frames = stats.second_frames;
        stats.last_rects = stats.second_rects;
        stats.last_pixels = stats.second_pixels;
        stats.last_tsc = stats.second_tsc;
        stats.last_max = stats.second_max;
        stats.second_frames = stats.second_rects = stats.second_pixels = 0;
        stats.second_tsc = stats.second_max = 0;
        stats.second_start = now;
    }
    mutex_unlock(&wm_lock);
}

void wm_stats(void) {
    if (!running) {
        kprintf("The desktop is not running (type desktop to start it)\n");
        return;
    }
    mutex_lock(&wm_lock);
    uint64_t f = stats.last_frames, frames = stats.frames;
    kprintf("Desktop: %lu frames in the last second (it draws only when something changes)\n", f);
    kprintf("  last second: %lu rectangles, %lu pixels composed, draw time %lu us a frame, at most %lu us\n",
            stats.last_rects, stats.last_pixels, f ? tsc_to_us(stats.last_tsc) / f : 0, tsc_to_us(stats.last_max));
    kprintf("  since it started: %lu frames, %lu rectangles, %lu pixels, %lu us a frame, at most %lu us\n",
            frames, stats.rects, stats.pixels, frames ? tsc_to_us(stats.tsc) / frames : 0, tsc_to_us(stats.max_tsc));
    kprintf("  %lu rectangles were inside one window's drawing area: drawn with one copy\n", stats.covered);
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
    const char *help = "Menu: inos or Windows key   Drag: title bar   Resize: corner   _: minimise";
    gfx_text(&background, background.width - gfx_text_width(help, 1) - 12, 6, help, RGB(200, 200, 200), 1);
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
            gfx_text(c, (c->width - gfx_text_width(time, 3)) / 2, 6, time, RGB(255, 255, 255), 3);
            gfx_text(c, (c->width - gfx_text_width(date, 1)) / 2, 60, date, RGB(148, 163, 184), 1);
            wm_show(w);
        }
        thread_sleep(100);
    }
    wm_close(w);
}

static bool open_clock(void) {
    struct window *w = wm_open("Clock", 1030, 50, 220, 84);
    if (w == NULL) return false;
    if (thread_create("clock", clock_main, w) >= 0) return true;
    wm_close(w);
    return false;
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
    terminal = wm_open("Terminal", 40, 60, 80 * 8, 24 * 16);   /* 80 x 24 characters */
    if (terminal == NULL) {                             /* no memory: give up */
        gfx_end();
        running = false;
        return;
    }
    menu_count = menu_load(menu_items);
    terminal->closable = false;
    terminal->resizable = true;
    console_set_target(&terminal->content);
    keyboard_set_sink(key_sink);
    open_picture();
    open_clock();
    /* New windows open on top. Put the terminal back there, so that
       what you type still goes to the shell. */
    mutex_lock(&wm_lock);
    raise_window(terminal);
    if (!terminal_shown) set_minimised(terminal, true);
    mutex_unlock(&wm_lock);
    int x, y;
    mouse_where(&x, &y);
    memset(&stats, 0, sizeof(stats));
    stats.second_start = tsc_now();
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
    bottom = terminal = focus = NULL;
    dragging = sizing = mouse_owner = NULL;
    outline.w = 0;
    menu_open = false;
    damage_count = 0;
    terminal_focused = true;
    gfx_end();
    running = false;
}

bool wm_start(bool show_terminal) {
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
    terminal_shown = show_terminal;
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
