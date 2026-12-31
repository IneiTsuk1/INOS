#include "virtio_gpu.h"
#include "dma.h"
#include "gfx.h"
#include "gpu.h"
#include "inos/errno.h"
#include "lock.h"
#include "memory.h"
#include "mutex.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "tsc.h"
#include "virgl.h"
#include "virtio_pci.h"

/* A virtio graphics card takes commands from a queue, each with room for its answer.
   It has "resources", pictures of its own. We make one of the screen's size, tell it
   which memory of ours is behind it, and have the monitor (a "scanout") show it. When
   something was drawn, TRANSFER copies those parts to the resource, and FLUSH puts
   them on the monitor. The pointer is a second, small resource, with a queue of its
   own so that it never waits for the picture.

   This one is also a VGA card, and shows the firmware's framebuffer until it is told
   to show a resource. A reset brings that back: it is how `stop` works.

   The kind that can draw in 3D (virtio-vga-gl) takes the same commands, and some more:
   resources in the host's graphics card, and SUBMIT_3D, whose words virgl.c writes.

   QEMU (8.2) may hang or crash when the card is reset, unless it was told to show nothing
   just before. Both kinds: while the VGA card shows, QEMU's main thread draws it now and
   then, and waits for our CPU meanwhile, which waits for that thread to do the reset. And
   3D: QEMU takes our picture off its window from the wrong thread, which keeps the window's
   OpenGL context. After that command neither happens: no VGA card, and no picture. */

#define VIRTIO_GPU_DEVICE 0x1050

#define GET_DISPLAY_INFO 0x0100
#define CREATE_2D        0x0101
#define UNREF            0x0102
#define SET_SCANOUT      0x0103
#define FLUSH            0x0104
#define TRANSFER_2D      0x0105
#define ATTACH_BACKING   0x0106
#define CTX_CREATE       0x0200
#define CTX_ATTACH       0x0202
#define CREATE_3D        0x0204
#define TRANSFER_TO_3D   0x0205
#define TRANSFER_FROM_3D 0x0206
#define SUBMIT_3D        0x0207
#define UPDATE_CURSOR    0x0300
#define MOVE_CURSOR      0x0301
#define OK_NODATA        0x1100
#define OK_DISPLAY_INFO  0x1101

#define FEATURE_VIRGL (1ull << 0)       /* it draws in 3D: virtio-vga-gl */

#define FORMAT_BGRA 1                   /* B8G8R8A8 in memory: 0xAARRGGBB */
#define FORMAT_BGRX 2                   /* the same without alpha */

struct header {
    uint32_t type, flags;
    uint64_t fence;
    uint32_t context, reserved;
};
struct area { uint32_t x, y, width, height; };

struct create_2d { struct header h; uint32_t resource, format, width, height; };
struct set_scanout { struct header h; struct area r; uint32_t scanout, resource; };
struct flush { struct header h; struct area r; uint32_t resource, reserved; };
struct transfer_2d { struct header h; struct area r; uint64_t offset; uint32_t resource, reserved; };
struct attach_backing {
    struct header h;
    uint32_t resource, entries;
    uint64_t address;                   /* the one entry */
    uint32_t length, reserved;
};
struct cursor {
    struct header h;
    uint32_t scanout, x, y, reserved;
    uint32_t resource, hot_x, hot_y, reserved2;
};
struct of_resource { struct header h; uint32_t resource, reserved; };        /* UNREF, CTX_ATTACH */
struct create_context { struct header h; uint32_t name_length, reserved; char name[64]; };
struct create_3d {
    struct header h;
    uint32_t resource, target, format, bind, width, height, depth, layers, last_level, samples, flags, reserved;
};
struct transfer_3d {
    struct header h;
    uint32_t x, y, z, width, height, depth;
    uint64_t offset;
    uint32_t resource, level, stride, layer_stride;
};
struct submit { struct header h; uint32_t bytes, reserved; };     /* and then the words */
struct monitors {
    struct header h;
    struct { struct area r; uint32_t enabled, flags; } modes[16];
};

enum { SCREEN = 1, POINTER = 2 };       /* our resources */

#define SLOTS 31                        /* commands at once, */
#define SLOT_BYTES 1024                 /* each has its command, */
#define SLOT_ANSWER 128                 /* and from here the answer */
#define LAST_SLOT SLOTS                 /* and one that is always free, for `stop` */
#define ALL_SLOTS (SLOTS + 1)           /* each takes two places in the queue, which has 64 */
#define CURSOR_SLOTS 16
#define CURSOR_BYTES 64
#define WORDS 16384                     /* of drawing commands, with a struct submit before each piece */
#define SUBMIT_WORDS ((int)(sizeof(struct submit) / 4))
#define Y_0_TOP 1
#define ANSWER_MS 2000                  /* a card that takes longer is broken */
#define SMALLEST_W 1024                 /* the desktop needs so much */
#define SMALLEST_H 768
#define LARGEST 8192

_Static_assert(sizeof(struct header) == 24 && sizeof(struct cursor) == 56 && sizeof(struct attach_backing) == 48,
               "as the standard has them");
_Static_assert(sizeof(struct transfer_2d) <= SLOT_ANSWER && sizeof(struct cursor) <= CURSOR_BYTES &&
               sizeof(struct create_context) <= SLOT_ANSWER, "a command fits");
_Static_assert(SLOT_ANSWER + sizeof(struct monitors) <= SLOT_BYTES, "and so does its answer");
_Static_assert(ALL_SLOTS * SLOT_BYTES % PAGE_SIZE == 0, "whole pages");

static struct {
    struct gpu gpu;
    struct virtio v;
    struct virtio_queue control, cursor;
    struct device_guard *guard;
    bool have_interrupts;               /* MSI-X works on this machine */
    bool gl;                            /* it is the kind for 3D */

    struct mutex commands;              /* one caller at a time, over all of a command's life */
    int count;                          /* commands in the slots, not sent yet */
    uint8_t *slots;
    uint64_t slots_phys;
    uint8_t *cursor_slots;              /* CURSOR_SLOTS, each CURSOR_BYTES */
    uint64_t cursor_phys;
    uint32_t *pointer;                  /* its picture */
    uint64_t pointer_phys;
    uint32_t *words;                    /* WORDS drawing commands, only if it can draw */
    uint64_t words_phys;
    int words_from, words_to;           /* those not in a slot yet, with room for the struct submit; */
    bool failed;                        /* a drawing command did */
    uint32_t *trial;                    /* what it drew first (virgl.h) */
    uint64_t trial_phys;
    int pitch;                          /* pixels from one row of the screen's picture to the next */
    int width, height;

    struct lock lock;                   /* guards the rest, and is held to ring a bell */
    struct wait_queue waiting;
    bool on;                            /* it may be given commands */
    bool interrupts;                    /* and says when they are done */
    bool pointer_shows;
    bool shows;                         /* a resource of ours is on the monitor, or may be */
    uint64_t picture, picture_bytes;    /* the memory that it may read, 0: none */
} card;
MUTEX_STATS(virtio_gpu, &card.commands, "virtio-gpu");

/* ---- Commands, with card.commands held ---------------------------------------- */

static uint8_t *slot(int i) { return card.slots + i * SLOT_BYTES; }

/* The next command: `bytes` long, zeroed but for its type. There is always room:
   whoever fills more than SLOTS calls run() in between. */
static void *command(uint32_t type, uint32_t bytes, uint32_t answer_bytes) {
    int i = card.count++;
    uint8_t *at = slot(i);
    uint64_t phys = card.slots_phys + (uint64_t)i * SLOT_BYTES;
    memset(at, 0, SLOT_ANSWER + sizeof(struct header));
    ((struct header *)at)->type = type;
    uint16_t d = (uint16_t)(2 * i);
    card.control.desc[d] = (struct virtio_desc){ phys, bytes, VIRTIO_DESC_NEXT, (uint16_t)(d + 1) };
    card.control.desc[d + 1] = (struct virtio_desc){ phys + SLOT_ANSWER, answer_bytes, VIRTIO_DESC_WRITE, 0 };
    return at;
}
#define COMMAND(type, kind) ((struct kind *)command(type, sizeof(struct kind), sizeof(struct header)))

static void interrupt(void *context) {
    (void)context;
    lock_acquire(&card.lock);
    wait_queue_wake_all(&card.waiting);
    lock_release(&card.lock);
}

/* Until the card has given back every command. False: it was switched off, it does
   not answer, or it talks nonsense. */
static bool wait_done(void) {
    uint64_t end = tsc_now() + ANSWER_MS * tsc_per_ms;
    struct thread *me = thread_current();
    lock_acquire(&card.lock);
    for (;;) {
        uint16_t left = card.on ? virtio_waiting(&card.control) : 0;
        bool nonsense = left > SLOTS, late = left && tsc_now() >= end;
        if (left == 0 || nonsense || late) {
            bool ok = card.on && !nonsense && !late;
            lock_release(&card.lock);
            if (nonsense) guard_strike(card.guard, "finished more commands than it was given");
            if (late) kprintf_error("virtio-gpu: the card does not answer\n");
            return ok;
        }
        wait_queue_add(&card.waiting, me);
        bool told = card.interrupts;
        lock_release(&card.lock);
        thread_block_timeout(told ? 100000000 : 200000);       /* look again now and then in any case */
        lock_acquire(&card.lock);
        wait_queue_remove(&card.waiting, me);
    }
}

/* Send the commands in the slots, and wait until they are done. */
static bool run(void) {
    int count = card.count;
    card.count = 0;
    lock_acquire(&card.lock);
    bool on = card.on;
    if (on) {
        for (int i = 0; i < count; i++) virtio_offer(&card.control, (uint16_t)(2 * i));
        virtio_kick(&card.control);
    }
    lock_release(&card.lock);
    if (!on || !wait_done()) return false;
    for (int i = 0; i < count; i++) {
        uint32_t asked = ((struct header *)slot(i))->type;
        uint32_t said = ((volatile struct header *)(slot(i) + SLOT_ANSWER))->type;
        if (said == (asked == GET_DISPLAY_INFO ? OK_DISPLAY_INFO : OK_NODATA)) continue;
        kprintf_error("virtio-gpu: command 0x%x failed: 0x%x\n", asked, said);
        return false;
    }
    return true;
}

/* ---- Drawing, for virgl.c --------------------------------------------------------- */

/* The words so far are a command. Its slot has only the answer. */
static void end_words(void) {
    int bytes = (card.words_to - card.words_from - SUBMIT_WORDS) * 4;
    if (bytes <= 0) return;
    struct submit *s = (struct submit *)(card.words + card.words_from);
    *s = (struct submit){ .h.type = SUBMIT_3D, .h.context = VIRGL_CONTEXT, .bytes = (uint32_t)bytes };
    int d = 2 * card.count;
    command(SUBMIT_3D, sizeof(*s), sizeof(struct header));
    card.control.desc[d].address = card.words_phys + (uint64_t)card.words_from * 4;
    card.control.desc[d].length = (uint32_t)sizeof(*s) + (uint32_t)bytes;
    card.words_from = card.words_to;
    card.words_to += SUBMIT_WORDS;
}

/* Everything so far is done, and all slots and words are free. */
static void run_drawing(void) {
    end_words();
    if (card.count && !card.failed && !run()) card.failed = true;
    card.count = 0;
    card.words_from = 0;
    card.words_to = SUBMIT_WORDS;
}

uint32_t *vgpu_words(int count) {
    if (card.words_to + count > WORDS) run_drawing();
    uint32_t *at = card.words + card.words_to;
    card.words_to += count;
    return at;
}

/* Another command, after the words so far. There is always a slot left for more words. */
static void *drawing_command(uint32_t type, uint32_t bytes) {
    end_words();
    if (card.count >= SLOTS - 1) run_drawing();
    struct header *h = command(type, bytes, sizeof(struct header));
    h->context = VIRGL_CONTEXT;
    return h;
}
#define DRAWING(type, kind) ((struct kind *)drawing_command(type, sizeof(struct kind)))

static void backing(struct attach_backing *a, uint32_t resource, uint64_t phys, uint64_t bytes) {
    a->resource = resource;
    a->entries = 1;
    a->address = phys;
    a->length = (uint32_t)bytes;
}

static void create_3d(struct create_3d *c, uint32_t resource, uint32_t target, uint32_t format, uint32_t bind, int width, int height) {
    c->resource = resource;
    c->target = target;
    c->format = format;
    c->bind = bind;
    c->width = (uint32_t)width;
    c->height = (uint32_t)height;
    c->depth = c->layers = 1;
}

void vgpu_make(uint32_t resource, uint32_t target, uint32_t format, uint32_t bind, int width, int height,
               uint64_t phys, uint64_t bytes) {
    create_3d(DRAWING(CREATE_3D, create_3d), resource, target, format, bind, width, height);
    if (bytes) backing(DRAWING(ATTACH_BACKING, attach_backing), resource, phys, bytes);
    DRAWING(CTX_ATTACH, of_resource)->resource = resource;
}

void vgpu_unmake(uint32_t resource) {
    DRAWING(UNREF, of_resource)->resource = resource;
}

void vgpu_transfer(uint32_t resource, const struct display_rect *part, uint64_t offset, uint32_t stride, bool to_card) {
    struct transfer_3d *t = DRAWING(to_card ? TRANSFER_TO_3D : TRANSFER_FROM_3D, transfer_3d);
    t->x = (uint32_t)part->x;
    t->y = (uint32_t)part->y;
    t->width = (uint32_t)part->width;
    t->height = (uint32_t)part->height;
    t->depth = 1;
    t->offset = offset;
    t->resource = resource;
    t->stride = stride;
}

void vgpu_flush(const struct display_rect *part) {
    struct flush *f = DRAWING(FLUSH, flush);
    f->r = (struct area){ (uint32_t)part->x, (uint32_t)part->y, (uint32_t)part->width, (uint32_t)part->height };
    f->resource = SCREEN;
}

bool vgpu_finish(void) {
    run_drawing();
    return !card.failed;
}

/* ---- For gfx.c ------------------------------------------------------------------ */

/* The monitor shows nothing: with card.lock held, or in a kernel that halts. The commands
   before it, if any, are done too when this returns. */
static void show_nothing(void) {
    struct { struct set_scanout s; uint8_t room[SLOT_ANSWER - sizeof(struct set_scanout)]; struct header answer; } *c;
    c = (void *)slot(LAST_SLOT);
    uint64_t phys = card.slots_phys + LAST_SLOT * SLOT_BYTES, end = tsc_now() + ANSWER_MS * tsc_per_ms;
    uint16_t d = 2 * LAST_SLOT;
    memset(c, 0, sizeof(*c));
    c->s.h.type = SET_SCANOUT;
    card.control.desc[d] = (struct virtio_desc){ phys, sizeof(c->s), VIRTIO_DESC_NEXT, (uint16_t)(d + 1) };
    card.control.desc[d + 1] = (struct virtio_desc){ phys + SLOT_ANSWER, sizeof(c->answer), VIRTIO_DESC_WRITE, 0 };
    virtio_offer(&card.control, d);
    virtio_kick(&card.control);
    while (virtio_waiting(&card.control) != 0 && tsc_now() < end) __asm__ volatile ("pause");
}

/* The firmware's framebuffer is back, and the card reads nothing more. Takes no lock, and
   never sleeps. False: it did not let itself be reset. */
static bool give_back(void) {
    if (!guard_is_cut(card.guard)) {
        show_nothing();
    } else if (card.gl && card.shows) {             /* it does not hear us, and reads nothing any more */
        kprintf_error("virtio-gpu: the 3D card was cut off while it showed the desktop: its screen stays as it is\n");
        return true;
    }
    card.shows = false;
    return virtio_reset(&card.v);
}

static void vgpu_stop(struct gpu *g) {
    (void)g;
    lock_acquire(&card.lock);
    bool was_on = card.on, quiet = true;
    uint64_t picture = card.picture;
    card.on = false;
    card.picture = 0;
    if (was_on) quiet = give_back();
    wait_queue_wake_all(&card.waiting);
    lock_release(&card.lock);
    if (!quiet) guard_cut(card.guard, "it could not be reset");     /* or it would go on reading */
    if (picture) {
        dma_forbid(card.guard, picture, card.picture_bytes);
        dma_flush(card.guard);
    }
}

static void vgpu_halt(struct gpu *g) {
    (void)g;
    if (card.on) give_back();
}

/* With card.commands held: a card that takes commands, and shows nothing of ours. */
static bool switch_on(void) {
    uint64_t features = FEATURE_VIRGL;
    bool interrupts, none;
    vgpu_stop(&card.gpu);
    card.count = 0;
    if (guard_is_cut(card.guard)) return false;
    if (!virtio_begin(&card.v, &features) ||
        !virtio_queue_start(&card.v, &card.control, card.have_interrupts ? 0 : -1, &interrupts) ||
        !virtio_queue_start(&card.v, &card.cursor, -1, &none)) {
        virtio_reset(&card.v);
        return false;
    }
    virtio_ready(&card.v);
    card.gl = features & FEATURE_VIRGL;
    card.gpu.draws = card.gl && card.words;
    lock_acquire(&card.lock);
    card.interrupts = interrupts;
    card.pointer_shows = false;
    card.on = true;
    lock_release(&card.lock);
    return true;
}

static bool vgpu_start(struct gpu *g, int *width, int *height) {
    mutex_lock(&card.commands);
    bool ok = switch_on();
    if (ok) {
        command(GET_DISPLAY_INFO, sizeof(struct header), sizeof(struct monitors));
        ok = run();
    }
    if (ok) {
        /* The size of the window it is shown in, or what the command line says. */
        const struct monitors *info = (const void *)(slot(0) + SLOT_ANSWER);
        struct area r = info->modes[0].r;
        bool sensible = info->modes[0].enabled && r.width <= LARGEST && r.height <= LARGEST;
        *width = sensible && r.width > SMALLEST_W ? (int)r.width : SMALLEST_W;
        *height = sensible && r.height > SMALLEST_H ? (int)r.height : SMALLEST_H;
    } else {
        vgpu_stop(g);
    }
    mutex_unlock(&card.commands);
    return ok;
}

static void new_picture(uint32_t resource, uint32_t format, int width, int height, uint64_t phys) {
    if (resource == SCREEN && card.gpu.draws) {     /* one that can be drawn on, and read */
        struct create_context *context = COMMAND(CTX_CREATE, create_context);
        context->h.context = VIRGL_CONTEXT;
        context->name_length = 4;
        memcpy(context->name, "inos", 4);
        struct create_3d *c = COMMAND(CREATE_3D, create_3d);
        create_3d(c, resource, 2, format, VIRGL_TARGET | VIRGL_SAMPLED | VIRGL_SCANOUT, width, height);
        c->flags = Y_0_TOP;
        struct of_resource *a = COMMAND(CTX_ATTACH, of_resource);
        a->h.context = VIRGL_CONTEXT;
        a->resource = resource;
    } else {
        struct create_2d *c = COMMAND(CREATE_2D, create_2d);
        c->resource = resource;
        c->format = format;
        c->width = (uint32_t)width;
        c->height = (uint32_t)height;
    }
    backing(COMMAND(ATTACH_BACKING, attach_backing), resource, phys, (uint64_t)width * (uint64_t)height * 4);
}

static void transfer(uint32_t resource, const struct gpu_rect *r, int pitch) {
    struct transfer_2d *t = COMMAND(TRANSFER_2D, transfer_2d);
    t->r = (struct area){ (uint32_t)r->x, (uint32_t)r->y, (uint32_t)r->w, (uint32_t)r->h };
    t->offset = ((uint64_t)r->y * (uint64_t)pitch + (uint64_t)r->x) * 4;
    t->resource = resource;
}

static void scanout(uint32_t resource) {
    struct set_scanout *s = COMMAND(SET_SCANOUT, set_scanout);
    if (resource) s->r = (struct area){ 0, 0, (uint32_t)card.width, (uint32_t)card.height };
    s->resource = resource;
}

/* With card.commands held. */
static bool show_parts(const struct gpu_rect *parts, int count) {
    for (int i = 0; i < count; i++) {
        transfer(SCREEN, &parts[i], card.pitch);
        if (card.count == SLOTS && !run()) return false;
    }
    for (int i = 0; i < count; i++) {           /* only now, so that they show together */
        struct flush *f = COMMAND(FLUSH, flush);
        const struct gpu_rect *r = &parts[i];
        f->r = (struct area){ (uint32_t)r->x, (uint32_t)r->y, (uint32_t)r->w, (uint32_t)r->h };
        f->resource = SCREEN;
        if (card.count == SLOTS && !run()) return false;
    }
    return card.count == 0 || run();
}

static bool vgpu_show(struct gpu *g, uint64_t phys, int width, int height, const uint32_t *pointer) {
    uint64_t bytes = (uint64_t)width * (uint64_t)height * 4;
    if (width <= 0 || height <= 0 || width > LARGEST || height > LARGEST) return false;
    if (!dma_allow(card.guard, phys, bytes, false)) return false;
    mutex_lock(&card.commands);
    lock_acquire(&card.lock);
    bool ok = card.on && card.picture == 0;
    if (ok) {
        card.picture = phys;                    /* from here on `stop` takes it back */
        card.picture_bytes = bytes;
    }
    lock_release(&card.lock);
    if (ok) {
        card.width = card.pitch = width;
        card.height = height;
        memcpy(card.pointer, pointer, GPU_POINTER * GPU_POINTER * 4);
        new_picture(SCREEN, FORMAT_BGRX, width, height, phys);
        new_picture(POINTER, FORMAT_BGRA, GPU_POINTER, GPU_POINTER, card.pointer_phys);
        transfer(POINTER, &(struct gpu_rect){ 0, 0, GPU_POINTER, GPU_POINTER }, GPU_POINTER);
        transfer(SCREEN, &(struct gpu_rect){ 0, 0, width, height }, width);
        scanout(SCREEN);
        card.shows = true;
        virgl_reset(SCREEN, width, height, phys);
        ok = run() && show_parts(&(struct gpu_rect){ 0, 0, width, height }, 1);
        if (!ok) vgpu_stop(g);
    } else {
        dma_forbid(card.guard, phys, bytes);
        dma_flush(card.guard);
    }
    mutex_unlock(&card.commands);
    return ok;
}

static bool vgpu_update(struct gpu *g, const struct gpu_rect *parts, int count) {
    (void)g;
    mutex_lock(&card.commands);
    bool ok = show_parts(parts, count);
    card.count = 0;
    mutex_unlock(&card.commands);
    return ok;
}

static bool vgpu_draw(struct gpu *g, const struct display_draw *commands, int count) {
    bool able = true;
    mutex_lock(&card.commands);
    card.failed = false;
    card.words_from = 0;
    card.words_to = SUBMIT_WORDS;
    bool ok = virgl_draw(commands, count, card.trial, card.trial_phys, &able);
    if (!able) g->draws = false;
    mutex_unlock(&card.commands);
    return ok;
}

static bool vgpu_blank(struct gpu *g, bool on) {
    (void)g;
    mutex_lock(&card.commands);
    scanout(on ? 0 : SCREEN);
    bool ok = run();
    mutex_unlock(&card.commands);
    return ok;
}

/* Nobody waits for the answer: the pointer has to keep up with the hand. */
static void vgpu_pointer(struct gpu *g, int x, int y, bool visible) {
    (void)g;
    for (int tries = 0; tries < 100; tries++) {
        lock_acquire(&card.lock);
        bool room = virtio_waiting(&card.cursor) < card.cursor.size;
        if (!card.on || (room && !visible && !card.pointer_shows)) {
            lock_release(&card.lock);
            return;
        }
        if (room) {
            uint16_t i = card.cursor.offered % card.cursor.size;    /* it takes them in order */
            struct cursor *c = (struct cursor *)(card.cursor_slots + i * CURSOR_BYTES);
            *c = (struct cursor){
                .h.type = visible == card.pointer_shows ? MOVE_CURSOR : UPDATE_CURSOR,
                .x = x > 0 ? (uint32_t)x : 0, .y = y > 0 ? (uint32_t)y : 0,
                .resource = visible ? POINTER : 0,
            };
            card.pointer_shows = visible;
            card.cursor.desc[i] = (struct virtio_desc){ card.cursor_phys + i * CURSOR_BYTES, sizeof(*c), 0, 0 };
            virtio_offer(&card.cursor, i);
            virtio_kick(&card.cursor);
            lock_release(&card.lock);
            return;
        }
        lock_release(&card.lock);
        thread_sleep(1);
    }
}

static const struct gpu_ops ops = {
    .start = vgpu_start, .show = vgpu_show, .update = vgpu_update, .draw = vgpu_draw, .pointer = vgpu_pointer,
    .blank = vgpu_blank, .stop = vgpu_stop, .halt = vgpu_halt,
};

/* ---- The driver ------------------------------------------------------------------- */

static bool setup(struct device *device) {
    device_enable(device);
    uint64_t pointer_pages = GPU_POINTER * GPU_POINTER * 4 / PAGE_SIZE;
    card.slots = dma_alloc(card.guard, ALL_SLOTS * SLOT_BYTES / PAGE_SIZE, PAGE_SIZE, &card.slots_phys);
    card.cursor_slots = dma_alloc(card.guard, 1, PAGE_SIZE, &card.cursor_phys);
    card.pointer = dma_alloc(card.guard, pointer_pages, PAGE_SIZE, &card.pointer_phys);
    if (!card.slots || !card.cursor_slots || !card.pointer || !virtio_reset(&card.v) ||
        !virtio_queue_make(&card.v, &card.control, 0, 2 * ALL_SLOTS) || card.control.size < 2 * ALL_SLOTS ||
        !virtio_queue_make(&card.v, &card.cursor, 1, CURSOR_SLOTS)) return false;
    void *context = &card;
    card.have_interrupts = pci_find_capability(&device->pci, 0x11) &&
                           device_interrupts(device, 1, interrupt, &context) == 1;
    int width, height;
    if (!vgpu_start(&card.gpu, &width, &height)) return false;      /* does it answer? */
    vgpu_stop(&card.gpu);
    if (card.gl) {                              /* without memory for this it shows pictures all the same */
        card.trial = dma_alloc(card.guard, VIRGL_TRIAL * VIRGL_TRIAL * 4 / PAGE_SIZE, PAGE_SIZE, &card.trial_phys);
        if (card.trial) card.words = dma_alloc(card.guard, WORDS * 4 / PAGE_SIZE, PAGE_SIZE, &card.words_phys);
    }
    card.gpu.model = card.gl ? "virtio-gpu with 3D" : "virtio-gpu";
    card.gpu.ops = &ops;
    kprintf("virtio-gpu: a graphics card%s, for %d x %d pixels\n", card.gl ? " with 3D" : "", width, height);
    return gpu_add(&card.gpu);
}

static int probe(struct device *device) {
    if (card.guard) return -ENOSPC;
    /* Another card's framebuffer would not come back when this one stops. */
    if (!gfx_screen_is_in(pci_bar_address(&device->pci, 0), pci_bar_size(&device->pci, 0))) return -ENODEV;
    card.guard = device->guard;
    if (!virtio_map(&card.v, device)) {
        card.guard = NULL;
        device_quiet(device);
        return -EIO;
    }
    if (setup(device)) return 0;
    device_interrupts_off(device);
    if (virtio_reset(&card.v)) device_quiet(device);
    card.guard = NULL;
    return -EIO;
}

static void lost(struct device *device) {
    (void)device;
    vgpu_stop(&card.gpu);
    gpu_lost(&card.gpu);
}

/* Only the kind that is a VGA card as well: see gpu.h. */
static const struct driver_match matches[] = {
    { VIRTIO_VENDOR_ID, VIRTIO_GPU_DEVICE, 0x03, 0x00, MATCH_ANY },
    { 0 },
};

const struct driver virtio_gpu_driver = {
    .name = "virtio-gpu", .class = DRIVER_DISPLAY,
    .needs = DRIVER_REGISTERS | DRIVER_DMA | DRIVER_INTERRUPTS,
    .matches = matches, .probe = probe, .lost = lost,
};
