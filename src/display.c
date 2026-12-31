#include "display.h"
#include "gfx.h"
#include "gpu.h"
#include "drawing.h"
#include "heap.h"
#include "inos/errno.h"
#include "keyboard.h"
#include "lock.h"
#include "memory.h"
#include "mouse.h"
#include "pmm.h"
#include "poll.h"
#include "shm.h"
#include "string.h"
#include "thread.h"

_Static_assert(DISPLAY_SHOW_MAX <= GFX_MAX_PARTS, "gfx.c takes them all");

/* There is one screen, so there is one of each of these. gfx.c decides who
   has the screen (gfx_begin_with fails if anyone does), and only the one
   who has it takes the keyboard and mouse. */
static struct mem_object *object;       /* the picture's pages: it owns them */

#define QUEUE 256
static struct input_event queue[QUEUE];
static uint32_t head, tail;
static struct wait_queue readers;
static struct lock queue_lock;          /* the sinks run in interrupt handlers */
LOCK_STATS(display, &queue_lock, "display input");

static void add_event(struct input_event e) {
    lock_acquire(&queue_lock);
    /* A program that is behind needs only the newest position: movements in
       a row, with the same buttons, become one. */
    struct input_event *last = head != tail ? &queue[(head + QUEUE - 1) % QUEUE] : NULL;
    if (last && e.type == INPUT_MOUSE && last->type == INPUT_MOUSE && last->buttons == e.buttons) {
        e.wheel += last->wheel;                     /* but every step of the wheel */
        *last = e;
    } else if ((head + 1) % QUEUE != tail) {        /* full: drop it */
        queue[head] = e;
        head = (head + 1) % QUEUE;
    }
    wait_queue_wake_all(&readers);
    lock_release(&queue_lock);
    poll_notify();
}

static void key_event(const struct key_event *e) {
    add_event((struct input_event){ .type = INPUT_KEY, .code = e->code, .state = e->state,
                                    .modifiers = e->modifiers, .key = e->key });
}

static bool mouse_moved(const struct mouse_event *e) {
    add_event((struct input_event){ .type = INPUT_MOUSE, .x = e->x, .y = e->y,
                                    .buttons = e->buttons, .wheel = e->wheel });
    return true;
}

/* The picture: contiguous pages, which the kernel reaches through the
   direct map and the program through mmap. NULL if out of memory. */
static struct mem_object *new_picture(uint64_t bytes, uint32_t **pixels) {
    uint64_t count = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t *frames = kmalloc(count * sizeof(uint64_t));
    uint64_t phys = frames ? pmm_alloc_contiguous(count, 0) : 0;
    struct mem_object *made = NULL;
    if (phys) {
        pmm_set_owner(phys, count, PAGE_GRAPHICS);
        *pixels = phys_to_virt(phys);
        memset(*pixels, 0, count * PAGE_SIZE);
        for (uint64_t i = 0; i < count; i++) frames[i] = phys + i * PAGE_SIZE;
        made = mem_object_for_frames(frames, count);
        for (uint64_t i = 0; i < count; i++) pmm_page_put(frames[i]);   /* the object has its own */
    }
    kfree(frames);
    return made;
}

void display_describe(struct display_info *info) {
    int width = 0, height = 0;
    gfx_screen_size(&width, &height);
    *info = (struct display_info){ .width = (uint32_t)width, .height = (uint32_t)height,
                                   .pitch = (uint32_t)width * 4 };
    mouse_where(&info->mouse_x, &info->mouse_y);
}

int64_t display_open(struct display_info *info) {
    int width, height, plain_width, plain_height;
    if (!gfx_screen_size(&plain_width, &plain_height)) return -ENODEV;
    if (!gfx_take(&width, &height)) return -EBUSY;
    uint32_t *pixels;
    struct mem_object *picture = new_picture((uint64_t)width * height * 4, &pixels);
    if (picture == NULL && (int64_t)width * height > (int64_t)plain_width * plain_height) {
        width = plain_width;                        /* a large monitor, and little memory */
        height = plain_height;
        picture = new_picture((uint64_t)width * height * 4, &pixels);
    }
    if (picture == NULL) {
        gfx_end();
        return -ENOMEM;
    }
    gfx_set_picture(pixels, width, height);
    drawing_begin(width, height);
    object = picture;
    lock_acquire(&queue_lock);
    head = tail = 0;
    lock_release(&queue_lock);
    struct mouse_event old;
    while (mouse_poll(&old)) { }                    /* from before it was ours */
    keyboard_set_event_sink(key_event);
    mouse_set_sink(mouse_moved);
    display_describe(info);
    return 0;
}

void display_close(void) {
    keyboard_set_event_sink(NULL);
    mouse_set_sink(NULL);
    struct mem_object *picture = object;
    object = NULL;
    gfx_end();                                      /* the next owner may come from here on */
    mem_object_put(picture);
}

struct mem_object *display_object(void) {
    mem_object_get(object);
    return object;
}

void display_present(int x, int y, int width, int height) {
    gfx_present(x, y, width, height);
}

void display_show(const struct display_rect *parts, int count) {
    struct gpu_rect all[DISPLAY_SHOW_MAX];
    for (int i = 0; i < count; i++) {
        all[i] = (struct gpu_rect){ parts[i].x, parts[i].y, parts[i].width, parts[i].height };
    }
    gfx_present_parts(all, count);
}

int64_t display_draw(const struct display_draw *commands, int count) {
    return drawing_do(commands, count);
}

void display_draw_changed(void) {
    add_event((struct input_event){ .type = INPUT_SCREEN });
}

void display_cursor(int x, int y, bool visible) {
    gfx_cursor(x, y, visible);
}

int64_t display_read(struct input_event *events, int count, bool nonblock) {
    struct thread *me = thread_current();
    int n = 0;
    lock_acquire(&queue_lock);
    while (head == tail) {
        if (nonblock) {
            lock_release(&queue_lock);
            return -EAGAIN;
        }
        wait_queue_add(&readers, me);
        lock_release(&queue_lock);
        bool ok = thread_block_interruptible();
        lock_acquire(&queue_lock);
        wait_queue_remove(&readers, me);
        if (!ok) {
            lock_release(&queue_lock);
            return -EINTR;
        }
    }
    while (n < count && head != tail) {
        events[n++] = queue[tail];
        tail = (tail + 1) % QUEUE;
    }
    lock_release(&queue_lock);
    return n;
}

bool display_has_input(void) {
    lock_acquire(&queue_lock);
    bool have = head != tail;
    lock_release(&queue_lock);
    return have;
}
