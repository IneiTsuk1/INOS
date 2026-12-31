#include <stdint.h>
#include <stdbool.h>
#include "heap.h"
#include "heap_internal.h"
#include "heapdebug.h"
#include "memory.h"
#include "pmm.h"
#include "print.h"
#include "lock.h"
#include "cpu.h"
#include "string.h"
#include "smpcall.h"

/* ---- Slab caches -----------------------------------------------------------

   Most allocations are small: a socket, a path, a TCP segment. The first-fit
   heap (firstfit.c) walks its whole list of blocks for each one, under one
   lock that every CPU shares, and kfree walks it again to merge neighbours.

   So small sizes get slab caches instead. Sizes are rounded up to a power
   of two from 16 to 1024 bytes, and each such class has its own pages,
   cut into equal objects, with the free ones on a list. Taking one or
   giving it back is a few instructions, whatever is allocated elsewhere.

   On top of that, each CPU keeps a small stack of free objects of every
   class (a "magazine"). It takes from and returns to its own first, with
   interrupts off but no lock, so CPUs do not wait for each other; only
   when its stack runs empty or full does it move a batch to or from the
   class's shared list, under that class's lock.

   Slab pages come straight from the PMM and are reached through the
   HHDM, so kfree tells them from heap blocks by their address. Each page
   starts with a header: its class, its own list of free objects, how many
   there are, and a bit for each object that says if someone has it. That
   bit is how kfree notices a double free. The links of the free lists are
   mixed with a secret number, and checked when they are followed: a write
   to a freed object is noticed there instead of handing out memory at an
   address of the writer's choice. A class keeps its pages that have a free object on a
   list. When every object of a page is free again, the page goes back to
   the PMM, except one empty page per class, kept for the next burst. */

#define SLAB_MIN_SHIFT   4
#define SLAB_HEADER      128        /* keeps objects aligned to cache lines */
#define MAGAZINE_SIZE    32         /* free objects each CPU keeps per class */
#define MAGAZINE_BATCH   16         /* moved to or from the shared lists at once */
#define KEEP_EMPTY       1          /* empty pages a class keeps instead of freeing */

struct free_object {
    uint64_t next;                  /* mixed: link_encode */
};

struct slab_page {
    uint64_t magic;                 /* page_magic */
    uint32_t class_index;
    uint32_t objects;               /* how many fit in the page */
    uint32_t free_count;            /* how many are on `free` now */
    struct free_object *free;
    struct slab_page *prev, *next;  /* the class's list of pages with free objects */
    uint64_t taken[PAGE_SIZE / 16 / 64];    /* a bit per object that kmalloc gave out */
};
_Static_assert(sizeof(struct slab_page) <= SLAB_HEADER, "the slab page header must fit");

struct slab_class {
    struct lock lock;
    struct slab_page *partial;      /* pages with at least one free object */
    uint64_t empty;                 /* of those, how many are wholly free */
    uint64_t pages;                 /* pages it holds now */
    uint64_t pages_returned;        /* pages it gave back to the PMM */
    uint64_t allocs, frees;         /* counted with atomics */
    uint64_t refills;               /* trips to the shared lists */
};

struct magazine {
    uint32_t count;
    void *objects[MAGAZINE_SIZE];
};

static struct slab_class classes[SLAB_CLASSES];
static struct magazine magazines[MAX_CPUS][SLAB_CLASSES];

static int class_for(size_t size) {
    int c = 0;
    while (((size_t)1 << (c + SLAB_MIN_SHIFT)) < size) c++;
    return c;
}

static size_t class_size(int c) { return (size_t)1 << (c + SLAB_MIN_SHIFT); }

size_t slab_room(size_t size) { return class_size(class_for(size)); }

static struct slab_page *page_of(const void *object) {
    return (struct slab_page *)((uint64_t)object & ~(uint64_t)(PAGE_SIZE - 1));
}

static uint64_t page_magic(const struct slab_page *p) { return heap_secret ^ (uint64_t)p; }

/* A link to `to`, kept in the free object `at`. (Its own inverse, for reading.) */
static uint64_t link_encode(const struct free_object *at, uint64_t to) {
    return to ^ heap_secret ^ (uint64_t)at >> 4;
}

/* Which object of page p is at `address`? -1 if none starts there. */
static int object_index(const struct slab_page *p, uint64_t address) {
    uint64_t offset = address - (uint64_t)p;
    int shift = (int)p->class_index + SLAB_MIN_SHIFT;
    if (offset < SLAB_HEADER || offset >= PAGE_SIZE) return -1;
    offset -= SLAB_HEADER;
    if ((offset & (((uint64_t)1 << shift) - 1)) != 0 || offset >> shift >= p->objects) return -1;
    return (int)(offset >> shift);
}

/* Follow the link in the free object `o` of page p. False if it does not lead
   to another object of the page (or to none): someone wrote over it. */
static bool link_follow(const struct slab_page *p, const struct free_object *o,
                        struct free_object **next) {
    uint64_t to = link_encode(o, o->next);
    if (to != 0 && object_index(p, to) < 0) return false;
    *next = (struct free_object *)to;
    return true;
}

/* Set or clear the object's bit; what it was before. Atomic: the page's
   other objects may be taken and freed on other CPUs at the same time. */
static bool mark_taken(struct slab_page *p, int index, bool taken) {
    uint64_t bit = 1ull << (index % 64);
    uint64_t old = taken ? __atomic_fetch_or(&p->taken[index / 64], bit, __ATOMIC_RELAXED)
                         : __atomic_fetch_and(&p->taken[index / 64], ~bit, __ATOMIC_RELAXED);
    return (old & bit) != 0;
}

static void partial_add(struct slab_class *k, struct slab_page *p) {
    p->prev = NULL;
    p->next = k->partial;
    if (k->partial) k->partial->prev = p;
    k->partial = p;
}

static void partial_remove(struct slab_class *k, struct slab_page *p) {
    if (p->prev) p->prev->next = p->next;
    else k->partial = p->next;
    if (p->next) p->next->prev = p->prev;
}

/* A new page for class c, cut into objects, on the partial list. Holds
   the class lock. */
static bool slab_grow(struct slab_class *k, int c) {
    uint64_t frame = pmm_alloc_page_for(PAGE_HEAP);
    if (frame == 0) return false;
    struct slab_page *p = phys_to_virt(frame);
    p->magic = page_magic(p);
    p->class_index = (uint32_t)c;
    p->objects = p->free_count = 0;
    p->free = NULL;
    memset(p->taken, 0, sizeof(p->taken));
    size_t size = class_size(c);
    for (size_t offset = SLAB_HEADER; offset + size <= PAGE_SIZE; offset += size) {
        struct free_object *o = (struct free_object *)((uint8_t *)p + offset);
        o->next = link_encode(o, (uint64_t)p->free);
        p->free = o;
        p->objects++;
        p->free_count++;
    }
    partial_add(k, p);
    k->empty++;
    k->pages++;
    return true;
}

/* Fill this CPU's magazine from the class's pages: up to a batch. Returns a
   free object whose link was written over, if it met one, else NULL. */
static struct free_object *magazine_refill(struct magazine *m, int c) {
    struct slab_class *k = &classes[c];
    struct free_object *broken = NULL;
    lock_acquire(&k->lock);
    k->refills++;
    while (m->count < MAGAZINE_BATCH) {
        if (k->partial == NULL && !slab_grow(k, c)) break;
        struct slab_page *p = k->partial;
        if (p->free_count == p->objects) k->empty--;     /* not empty any more */
        struct free_object *o = p->free, *next;
        if (!link_follow(p, o, &next)) {
            /* The rest of the page's free objects cannot be reached now: do
               without them, and never give the page back. */
            broken = o;
            p->free = NULL;
            p->free_count = 0;
            partial_remove(k, p);
            continue;
        }
        p->free = next;
        p->free_count--;
        if (p->free_count == 0) partial_remove(k, p);    /* full: off the list */
        m->objects[m->count++] = o;
    }
    lock_release(&k->lock);
    return broken;
}

/* Give a batch from this CPU's full magazine back to the objects' pages,
   and the pages that become empty back to the PMM. */
static void magazine_drain(struct magazine *m, int c, uint32_t keep) {
    struct slab_class *k = &classes[c];
    uint64_t release[MAGAZINE_SIZE];
    int n = 0;
    lock_acquire(&k->lock);
    while (m->count > keep) {
        struct free_object *o = m->objects[--m->count];
        struct slab_page *p = page_of(o);
        if (p->free_count == 0) partial_add(k, p);      /* was full: back on the list */
        o->next = link_encode(o, (uint64_t)p->free);
        p->free = o;
        p->free_count++;
        if (p->free_count == p->objects) {
            if (k->empty < KEEP_EMPTY) {
                k->empty++;
            } else {
                partial_remove(k, p);
                p->magic = 0;
                k->pages--;
                k->pages_returned++;
                release[n++] = (uint64_t)p - hhdm_offset;
            }
        }
    }
    lock_release(&k->lock);
    for (int i = 0; i < n; i++) pmm_free_page(release[i]);     /* outside the lock */
}

void *slab_alloc(size_t size, uint64_t caller) {
    int c = class_for(size);
    /* Interrupts off: we cannot move to another CPU, and an interrupt
       handler on this CPU cannot use the magazine halfway through. */
    uint64_t flags = interrupts_off();
    struct magazine *m = &magazines[cpu_current()->index][c];
    bool refill = m->count == 0;
    struct free_object *broken = refill ? magazine_refill(m, c) : NULL;
    void *object = m->count ? m->objects[--m->count] : NULL;
    if (object) {
        struct slab_page *p = page_of(object);
        int index = p->magic == page_magic(p) ? object_index(p, (uint64_t)object) : -1;
        if (index >= 0) {
            mark_taken(p, index, true);
        } else {                    /* the page's header was written over: do without it */
            broken = object;
            object = NULL;
        }
    }
    interrupts_restore(flags);
    if (broken) heap_bad_free(HEAP_CORRUPT, broken, caller);
    else if (refill) heap_report_pending();     /* now and then is enough */
    if (object) __atomic_add_fetch(&classes[c].allocs, 1, __ATOMIC_RELAXED);
    return object;
}

void slab_free(void *pointer, uint64_t caller) {
    struct slab_page *header = page_of(pointer);
    int index = header->magic == page_magic(header) ? object_index(header, (uint64_t)pointer) : -1;
    if (index < 0) {
        heap_bad_free(HEAP_INVALID_FREE, pointer, caller);
        return;
    }
    if (!mark_taken(header, index, false)) {
        heap_bad_free(HEAP_DOUBLE_FREE, pointer, caller);
        return;
    }
    int c = (int)header->class_index;
    __atomic_add_fetch(&classes[c].frees, 1, __ATOMIC_RELAXED);
    uint64_t flags = interrupts_off();
    struct magazine *m = &magazines[cpu_current()->index][c];
    if (m->count == MAGAZINE_SIZE) magazine_drain(m, c, MAGAZINE_SIZE - MAGAZINE_BATCH);
    m->objects[m->count++] = pointer;
    interrupts_restore(flags);
}

bool slab_damage_link(void *object) {
    struct slab_page *p = page_of(object);
    struct slab_class *k = &classes[p->class_index];
    bool found = false;
    lock_acquire(&k->lock);
    for (struct free_object *o = p->free; o && !found; ) {
        found = o == object;
        if (found) o->next ^= 0xFF;
        else if (!link_follow(p, o, &o)) break;
    }
    lock_release(&k->lock);
    return found;
}

/* Is class c's list of pages, and each page's list of objects, whole? */
bool slab_class_ok(int c, uint64_t *bad) {
    struct slab_class *k = &classes[c];
    bool ok = true;
    lock_acquire(&k->lock);
    uint64_t empty = 0;
    for (struct slab_page *p = k->partial, *prev = NULL; p && ok; prev = p, p = p->next) {
        *bad = (uint64_t)p;
        ok = p->magic == page_magic(p) && p->class_index == (uint32_t)c && p->prev == prev &&
             p->free_count > 0 && p->free_count <= p->objects;
        uint32_t n = 0;
        struct free_object *o = ok ? p->free : NULL;
        while (ok && o != NULL && n <= p->free_count) {
            int i = object_index(p, (uint64_t)o);
            *bad = (uint64_t)o;
            n++;
            ok = i >= 0 && !(__atomic_load_n(&p->taken[i / 64], __ATOMIC_RELAXED) & 1ull << (i % 64)) &&
                 link_follow(p, o, &o);
        }
        if (ok) *bad = (uint64_t)p;
        ok = ok && n == p->free_count;
        if (ok && n == p->objects) empty++;
    }
    if (ok && empty != k->empty) ok = false;
    lock_release(&k->lock);
    return ok;
}

/* Empty this CPU's magazines into the pages, so wholly free pages can go
   back to the PMM. Runs on each CPU in turn (smp_call). */
static void flush_this_cpu(void *arg) {
    (void)arg;
    uint64_t flags = interrupts_off();
    for (int c = 0; c < SLAB_CLASSES; c++) {
        magazine_drain(&magazines[cpu_current()->index][c], c, 0);
    }
    interrupts_restore(flags);
}

void slab_flush(void) {
    if (heapdebug_on) heapdebug_flush();        /* freed objects that wait there */
    flush_this_cpu(NULL);
    smp_call_others(flush_this_cpu, NULL);
}

void slab_list(void) {
    kprintf("Slab caches %s (each CPU keeps up to %d free objects per size):\n",
            slab_enabled() ? "on" : "off", MAGAZINE_SIZE);
    kprintf("    size  pages  returned      in use      allocs   shared-list trips\n");
    for (int c = 0; c < SLAB_CLASSES; c++) {
        struct slab_class *k = &classes[c];
        uint64_t allocs = __atomic_load_n(&k->allocs, __ATOMIC_RELAXED);
        uint64_t frees = __atomic_load_n(&k->frees, __ATOMIC_RELAXED);
        kprintf("  %6lu  %5lu  %8lu  %10lu  %10lu  %10lu\n", (uint64_t)class_size(c), k->pages,
                k->pages_returned, allocs - frees, allocs, k->refills);
    }
}
