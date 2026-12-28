#include <stdint.h>
#include <stdbool.h>
#include "heap.h"
#include "heap_internal.h"
#include "heapdebug.h"
#include "canary.h"
#include "cmdline.h"
#include "memory.h"
#include "pmm.h"
#include "vmm.h"
#include "print.h"
#include "lock.h"
#include "tlb.h"
#include "cpu.h"
#include "string.h"
#include "smpcall.h"

/* Threads share the heap: only one may change the block list at a time. */
static struct lock heap_lock;
LOCK_STATS(heap, &heap_lock, "heap");

/* The heap lives at its own virtual address, far from everything else,
   and grows upwards one page at a time. */
#define HEAP_START KERNEL_HEAP_START
#define HEAP_MAX   (KERNEL_HEAP_END - KERNEL_HEAP_START)     /* stop at 64 MiB */

/* Every block, used or free, starts with this header. */
struct block {
    size_t size;            /* bytes available after the header */
    bool free;
    struct block *next;     /* the block that follows in memory  */
    uint64_t magic;         /* block_magic: kfree checks that this is one */
};
_Static_assert(sizeof(struct block) <= 32, "the header stays 32 bytes");

#define HEADER_SIZE ((sizeof(struct block) + 15) & ~(size_t)15)  /* 32 bytes */
#define MIN_SPLIT   (HEADER_SIZE + 16)   /* don't make free blocks smaller than this */

static struct block *first;      /* the lowest block */
static uint64_t heap_end;        /* end of the mapped heap area */
static uint64_t pages_returned;  /* pages given back by shrink() (step 38) */

/* Step 38: when the end of the heap is free, give the pages back. */
#define KEEP_FREE   (16 * 1024)       /* keep this much free at the end, for the next kmalloc */
#define SHRINK_AT   (64 * 1024)       /* but only bother once 64 KiB more is free */
#define BATCH_PAGES 64                /* unmap, shoot down and free this many at a time */

uint64_t heap_secret;
static uint64_t heap_allocs;     /* times this heap was asked, and not the slabs or vmalloc */

static uint64_t block_magic(const struct block *b) { return heap_secret ^ (uint64_t)b; }

/* Map one more page at the end of the heap. Returns false if out of memory. */
static bool grow_one_page(void) {
    if (heap_end + PAGE_SIZE > HEAP_START + HEAP_MAX) return false;
    uint64_t frame = pmm_alloc_page_for(PAGE_HEAP);
    if (frame == 0) return false;
    if (!vmm_map(heap_end, frame, PTE_WRITABLE | PTE_NO_EXECUTE)) {
        pmm_free_page(frame);
        return false;
    }
    heap_end += PAGE_SIZE;
    return true;
}

void heap_init(void) {
    heap_secret = canary_new();
    heap_secret |= heap_secret >> 56;           /* a canary's lowest byte is 0 */
    if (cmdline_has("heapdebug")) heapdebug_init();
    heap_end = HEAP_START;
    grow_one_page();
    first = (struct block *)HEAP_START;
    first->size = PAGE_SIZE - HEADER_SIZE;
    first->free = true;
    first->next = NULL;
    first->magic = block_magic(first);
    kprintf("Heap: starts at %p\n", (void *)HEAP_START);
}

/* If a free block is much bigger than needed, cut the rest off as a new free block. */
static void split(struct block *b, size_t size) {
    if (b->size >= size + MIN_SPLIT) {
        struct block *rest = (struct block *)((uint8_t *)b + HEADER_SIZE + size);
        rest->size = b->size - size - HEADER_SIZE;
        rest->free = true;
        rest->next = b->next;
        rest->magic = block_magic(rest);
        b->size = size;
        b->next = rest;
    }
}

static void *kmalloc_unlocked(size_t size) {
    if (size == 0 || size > SIZE_MAX - 15) return NULL;   /* rounding up must not wrap */
    size = (size + 15) & ~(size_t)15;          /* keep every block 16-byte aligned */

    for (;;) {
        /* First fit: walk the blocks and take the first free one that is big enough. */
        struct block *last = NULL;
        for (struct block *b = first; b != NULL; b = b->next) {
            if (b->free && b->size >= size) {
                split(b, size);
                b->free = false;
                return (uint8_t *)b + HEADER_SIZE;
            }
            last = b;
        }

        /* Nothing fits: map another page and add it to the last block, or
           start a new block if the last one is in use. */
        uint64_t old_end = heap_end;
        if (!grow_one_page()) return NULL;
        if (last->free) {
            last->size += PAGE_SIZE;
        } else {
            struct block *b = (struct block *)old_end;
            b->size = PAGE_SIZE - HEADER_SIZE;
            b->free = true;
            b->next = NULL;
            b->magic = block_magic(b);
            last->next = b;
        }
    }
}

static void *heap_alloc(size_t size) {
    lock_acquire(&heap_lock);
    void *result = kmalloc_unlocked(size);
    heap_allocs++;
    lock_release(&heap_lock);
    return result;
}

/* If the last block is free and large, unmap the pages at its end and
   give their frames back to the PMM. Other CPUs may still have those
   pages in their TLBs: the frames are freed only after a TLB shootdown,
   or a CPU could write through a stale entry into a frame that already
   belongs to someone else. */
static void shrink(void) {
    struct block *last = first;
    while (last->next) last = last->next;
    if (!last->free) return;
    uint64_t keep_end = align_up((uint64_t)last + HEADER_SIZE + KEEP_FREE);
    if (keep_end >= heap_end || heap_end - keep_end < SHRINK_AT) return;

    last->size = keep_end - (uint64_t)last - HEADER_SIZE;
    while (heap_end > keep_end) {
        uint64_t frames[BATCH_PAGES];
        int n = 0;
        uint64_t end = heap_end;
        while (n < BATCH_PAGES && heap_end > keep_end) {
            heap_end -= PAGE_SIZE;
            frames[n++] = vmm_unmap(heap_end);      /* this CPU forgets it at once */
        }
        tlb_shootdown(heap_end, end);               /* now every CPU has */
        for (int i = 0; i < n; i++) pmm_free_page(frames[i]);
        pages_returned += n;
    }
}

void heap_stats(uint64_t *mapped, uint64_t *returned) {
    lock_acquire(&heap_lock);
    *mapped = heap_end - HEAP_START;
    *returned = pages_returned;
    lock_release(&heap_lock);
}

uint64_t heap_alloc_count(void) {
    return __atomic_load_n(&heap_allocs, __ATOMIC_RELAXED);
}

/* kfree got something it must not free: say so, and leave it alone. */
static void bad_free(enum heap_error_kind kind, const void *pointer, uint64_t caller) {
    struct heap_error e = { .kind = kind, .address = (uint64_t)pointer, .found_by = caller };
    heap_report(&e);
}

static void heap_free(void *pointer, uint64_t caller) {
    uint64_t address = (uint64_t)pointer;
    lock_acquire(&heap_lock);
    struct block *b = (struct block *)(address - HEADER_SIZE);
    bool ok = address >= HEAP_START + HEADER_SIZE && address < heap_end && address % 16 == 0 &&
              b->magic == block_magic(b);
    if (!ok || b->free) {
        lock_release(&heap_lock);
        bad_free(ok ? HEAP_DOUBLE_FREE : HEAP_INVALID_FREE, pointer, caller);
        return;
    }
    b->free = true;

    /* Merge neighbouring free blocks so the heap does not break into crumbs. */
    for (struct block *x = first; x != NULL; x = x->next) {
        while (x->free && x->next != NULL && x->next->free) {
            x->next->magic = 0;                 /* no block starts there any more */
            x->size += HEADER_SIZE + x->next->size;
            x->next = x->next->next;
        }
    }
    shrink();
    lock_release(&heap_lock);
}

/* ---- Slab caches -----------------------------------------------------------

   Most allocations are small: a socket, a path, a TCP segment. The heap
   above walks its whole list of blocks for each one (first fit), under one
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

#define SLAB_CLASSES     7          /* 16, 32, 64, 128, 256, 512, 1024 */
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
static bool slab_on = true;

static int class_for(size_t size) {
    int c = 0;
    while (((size_t)1 << (c + SLAB_MIN_SHIFT)) < size) c++;
    return c;
}

static size_t class_size(int c) { return (size_t)1 << (c + SLAB_MIN_SHIFT); }

static bool is_slab_object(const void *pointer) {
    return (uint64_t)pointer >= hhdm_offset && (uint64_t)pointer < HEAP_START;
}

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

static void *slab_alloc(int c, uint64_t caller) {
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
    if (broken) bad_free(HEAP_CORRUPT, broken, caller);
    else if (refill) heap_report_pending();     /* now and then is enough */
    if (object) __atomic_add_fetch(&classes[c].allocs, 1, __ATOMIC_RELAXED);
    return object;
}

static void slab_free(void *pointer, uint64_t caller) {
    struct slab_page *header = page_of(pointer);
    int index = header->magic == page_magic(header) ? object_index(header, (uint64_t)pointer) : -1;
    if (index < 0) {
        bad_free(HEAP_INVALID_FREE, pointer, caller);
        return;
    }
    if (!mark_taken(header, index, false)) {
        bad_free(HEAP_DOUBLE_FREE, pointer, caller);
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
static bool slab_class_ok(int c, uint64_t *bad) {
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

/* The blocks of the first-fit heap must follow each other to its end. */
static bool blocks_ok(uint64_t *bad) {
    bool ok = true;
    lock_acquire(&heap_lock);
    uint64_t at = HEAP_START;
    for (struct block *b = first; b && ok; b = b->next) {
        *bad = (uint64_t)b;
        ok = (uint64_t)b == at && b->magic == block_magic(b) && b->size <= heap_end - at - HEADER_SIZE;
        if (ok) at += HEADER_SIZE + b->size;
    }
    ok = ok && at == heap_end;
    lock_release(&heap_lock);
    return ok;
}

uint64_t heap_check(void) {
    uint64_t errors = 0, bad = 0;
    for (int c = 0; c <= SLAB_CLASSES; c++) {
        if (c < SLAB_CLASSES ? slab_class_ok(c, &bad) : blocks_ok(&bad)) continue;
        bad_free(HEAP_CORRUPT, (void *)bad, (uint64_t)__builtin_return_address(0));
        errors++;
    }
    return heapdebug_on ? errors + heapdebug_check() : errors;
}

/* ---- Big allocations: whole pages ------------------------------------------

   Above 1 KiB, kmalloc no longer uses the first-fit heap (a global lock, a
   walk of every block, and holes that never quite fit the next request).

   Up to one page: a whole frame from the PMM, reached through the HHDM.
   Its address is page aligned, which a slab object never is (each slab
   page starts with its header), so kfree tells the two apart by that.

   Bigger: vmalloc. Frames need not be contiguous: they are mapped one by
   one into a region of the kernel's address space kept for this, with an
   unmapped guard page after each allocation, so an overrun faults instead
   of corrupting the next one. Two bitmaps describe the region: which
   pages are taken (guards included), and which page ends an allocation. */

#define VMALLOC_PAGES ((VMALLOC_END - VMALLOC_START) / PAGE_SIZE)    /* 1 GiB of addresses */

static uint64_t vm_used[VMALLOC_PAGES / 64];
static uint64_t vm_last[VMALLOC_PAGES / 64];
static uint64_t vm_hint;                            /* where the next search starts */
static uint64_t vm_areas, vm_pages, page_allocs;    /* now in use */
static struct lock vmalloc_lock;
LOCK_STATS(vmalloc, &vmalloc_lock, "vmalloc");

static bool bit_get(const uint64_t *map, uint64_t i) { return map[i / 64] & (1ull << (i % 64)); }
static void bit_set(uint64_t *map, uint64_t i)       { map[i / 64] |= 1ull << (i % 64); }
static void bit_clear(uint64_t *map, uint64_t i)     { map[i / 64] &= ~(1ull << (i % 64)); }

/* Find `n` free pages in a row (first fit from the hint, then from the
   start) and mark them taken, the last one as an end. With the lock. */
static bool vm_reserve(uint64_t n, uint64_t *out) {
    for (int pass = 0; pass < 2; pass++) {
        uint64_t i = pass == 0 ? vm_hint : 0;
        uint64_t stop = pass == 0 ? VMALLOC_PAGES : vm_hint;
        while (i + n <= VMALLOC_PAGES && i < stop) {
            uint64_t run = 0;
            while (run < n && !bit_get(vm_used, i + run)) run++;
            if (run == n) {
                for (uint64_t k = 0; k < n; k++) bit_set(vm_used, i + k);
                bit_set(vm_last, i + n - 1);
                vm_hint = i + n;
                *out = i;
                return true;
            }
            i += run + 1;
        }
    }
    return false;
}

static void vm_release(uint64_t first) {
    uint64_t i = first;
    for (;;) {
        bool last = bit_get(vm_last, i);
        bit_clear(vm_used, i);
        bit_clear(vm_last, i);
        if (last) break;
        i++;
    }
    if (first < vm_hint) vm_hint = first;
}

/* In debug mode the addresses of the last areas that were freed stay
   unused for a while (their memory does not): a pointer that is used too
   late then hits an unmapped page, not somebody else's new area. */
#define VM_RESTING 64
static uint64_t vm_resting[VM_RESTING];             /* first page + 1; 0: none */
static int vm_resting_next;

/* With the lock. */
static void vm_retire(uint64_t first) {
    if (heapdebug_on) {
        uint64_t oldest = vm_resting[vm_resting_next];
        vm_resting[vm_resting_next] = first + 1;
        vm_resting_next = (vm_resting_next + 1) % VM_RESTING;
        if (oldest == 0) return;
        first = oldest - 1;
    }
    vm_release(first);
}

static void vm_wake_all(void) {
    for (int i = 0; i < VM_RESTING; i++) {
        if (vm_resting[i]) vm_release(vm_resting[i] - 1);
        vm_resting[i] = 0;
    }
}

static void *pages_alloc(size_t size) {
    if (size == 0 || size > (VMALLOC_PAGES - 1) * PAGE_SIZE) return NULL;
    uint64_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t first;
    lock_acquire(&vmalloc_lock);
    bool ok = vm_reserve(pages + 1, &first);         /* + the guard page */
    if (!ok && heapdebug_on) {
        vm_wake_all();
        ok = vm_reserve(pages + 1, &first);
    }
    lock_release(&vmalloc_lock);
    if (!ok) return NULL;
    uint64_t start = VMALLOC_START + first * PAGE_SIZE;
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t frame = pmm_alloc_page_for(PAGE_HEAP);
        /* vmm_map may add a page table; the region's PDPT entries are
           shared by every CPU, so two adding at once would race: lock. */
        lock_acquire(&vmalloc_lock);
        bool mapped = frame && vmm_map(start + i * PAGE_SIZE, frame, PTE_WRITABLE | PTE_NO_EXECUTE);
        lock_release(&vmalloc_lock);
        if (!mapped) {
            if (frame) pmm_free_page(frame);
            /* Undo: nobody has seen these addresses, but this CPU mapped them. */
            for (uint64_t k = 0; k < i; k++) pmm_free_page(vmm_unmap(start + k * PAGE_SIZE));
            lock_acquire(&vmalloc_lock);
            vm_release(first);
            lock_release(&vmalloc_lock);
            return NULL;
        }
    }
    __atomic_add_fetch(&vm_areas, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&vm_pages, pages, __ATOMIC_RELAXED);
    return (void *)start;
}

static bool is_vmalloc(const void *pointer) {
    uint64_t a = (uint64_t)pointer;
    return a >= VMALLOC_START && a < VMALLOC_START + VMALLOC_PAGES * PAGE_SIZE;
}

static void pages_free(void *pointer, uint64_t caller) {
    uint64_t a = (uint64_t)pointer;
    uint64_t first = (a - VMALLOC_START) / PAGE_SIZE;
    /* With the lock: the area before this one may be taken or given back right
       now, and half of that would look like a pointer into its middle. */
    lock_acquire(&vmalloc_lock);
    bool ok = is_vmalloc(pointer) && (a & (PAGE_SIZE - 1)) == 0 && bit_get(vm_used, first) &&
              (first == 0 || !bit_get(vm_used, first - 1) || bit_get(vm_last, first - 1));
    lock_release(&vmalloc_lock);
    if (!ok) {
        bad_free(HEAP_INVALID_FREE, pointer, caller);
        return;
    }
    /* The pages up to the guard (the end bit is on the guard page). */
    uint64_t pages = 0;
    while (!bit_get(vm_last, first + pages)) pages++;
    uint64_t frames[64];
    for (uint64_t done = 0; done < pages;) {
        uint64_t n = pages - done < 64 ? pages - done : 64;
        uint64_t from = a + done * PAGE_SIZE;
        for (uint64_t k = 0; k < n; k++) frames[k] = vmm_unmap(from + k * PAGE_SIZE);
        tlb_shootdown(from, from + n * PAGE_SIZE);   /* before the frames are reused */
        for (uint64_t k = 0; k < n; k++) pmm_free_page(frames[k]);
        done += n;
    }
    lock_acquire(&vmalloc_lock);
    vm_retire(first);
    lock_release(&vmalloc_lock);
    __atomic_sub_fetch(&vm_areas, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&vm_pages, pages, __ATOMIC_RELAXED);
}

void vmalloc_stats(uint64_t *areas, uint64_t *pages, uint64_t *whole_pages) {
    *areas = __atomic_load_n(&vm_areas, __ATOMIC_RELAXED);
    *pages = __atomic_load_n(&vm_pages, __ATOMIC_RELAXED);
    *whole_pages = __atomic_load_n(&page_allocs, __ATOMIC_RELAXED);
}

static void *plain_alloc(size_t size, uint64_t caller) {
    if (!slab_on) return heap_alloc(size);           /* the old way, to compare */
    if (size <= SLAB_MAX_SIZE) return slab_alloc(class_for(size), caller);
    if (size <= PAGE_SIZE) {
        uint64_t frame = pmm_alloc_page_for(PAGE_HEAP);
        if (frame == 0) return NULL;
        __atomic_add_fetch(&page_allocs, 1, __ATOMIC_RELAXED);
        return phys_to_virt(frame);
    }
    return pages_alloc(size);
}

static void plain_free(void *pointer, uint64_t caller) {
    if (is_vmalloc(pointer)) {
        pages_free(pointer, caller);
    } else if (is_slab_object(pointer) && ((uint64_t)pointer & (PAGE_SIZE - 1)) == 0) {
        __atomic_sub_fetch(&page_allocs, 1, __ATOMIC_RELAXED);
        pmm_free_page((uint64_t)pointer - hhdm_offset);
    } else if (is_slab_object(pointer)) {
        slab_free(pointer, caller);
    } else {
        heap_free(pointer, caller);
    }
}

void *heap_raw_alloc(size_t size, bool pages, size_t *room) {
    if (pages) *room = align_up(size);
    else if (slab_on && size <= SLAB_MAX_SIZE) *room = class_size(class_for(size));
    else *room = (size + 15) & ~(size_t)15;
    return pages ? pages_alloc(size) : plain_alloc(size, 0);
}

void heap_raw_free(void *pointer, uint64_t caller) {
    plain_free(pointer, caller);
}

void *kmalloc(size_t size) {
    uint64_t caller = (uint64_t)__builtin_return_address(0);
    if (size == 0) return NULL;
    if (heapdebug_on) return heapdebug_alloc(size, caller, false);
    return plain_alloc(size, caller);
}

void kfree(void *pointer) {
    uint64_t caller = (uint64_t)__builtin_return_address(0);
    if (pointer == NULL) return;
    if (heapdebug_on) heapdebug_free(pointer, caller);
    else plain_free(pointer, caller);
}

void *vmalloc(size_t size) {
    if (heapdebug_on) return heapdebug_alloc(size, (uint64_t)__builtin_return_address(0), true);
    return pages_alloc(size);
}

void vfree(void *pointer) {
    uint64_t caller = (uint64_t)__builtin_return_address(0);
    if (pointer == NULL) return;
    if (heapdebug_on) heapdebug_free(pointer, caller);
    else pages_free(pointer, caller);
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

void slab_enable(bool on) {
    slab_on = on;       /* objects already handed out still go back where they came from */
}

bool slab_enabled(void) {
    return slab_on;
}

void slab_list(void) {
    kprintf("Slab caches %s (each CPU keeps up to %d free objects per size):\n",
            slab_on ? "on" : "off", MAGAZINE_SIZE);
    kprintf("    size  pages  returned      in use      allocs   shared-list trips\n");
    for (int c = 0; c < SLAB_CLASSES; c++) {
        struct slab_class *k = &classes[c];
        uint64_t allocs = __atomic_load_n(&k->allocs, __ATOMIC_RELAXED);
        uint64_t frees = __atomic_load_n(&k->frees, __ATOMIC_RELAXED);
        kprintf("  %6lu  %5lu  %8lu  %10lu  %10lu  %10lu\n", (uint64_t)class_size(c), k->pages,
                k->pages_returned, allocs - frees, allocs, k->refills);
    }
}
