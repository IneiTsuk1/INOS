#include <stdint.h>
#include <stdbool.h>
#include "heap.h"
#include "memory.h"
#include "pmm.h"
#include "vmm.h"
#include "print.h"
#include "lock.h"
#include "tlb.h"
#include "cpu.h"
#include "string.h"

/* Threads share the heap: only one may change the block list at a time. */
static struct lock heap_lock;

/* The heap lives at its own virtual address, far from everything else,
   and grows upwards one page at a time. */
#define HEAP_START 0xffffc00000000000ull
#define HEAP_MAX   (64ull * 1024 * 1024)     /* stop at 64 MiB */

/* Every block, used or free, starts with this header. */
struct block {
    size_t size;            /* bytes available after the header */
    bool free;
    struct block *next;     /* the block that follows in memory  */
};

#define HEADER_SIZE ((sizeof(struct block) + 15) & ~(size_t)15)  /* 32 bytes */
#define MIN_SPLIT   (HEADER_SIZE + 16)   /* don't make free blocks smaller than this */

static struct block *first;      /* the lowest block */
static uint64_t heap_end;        /* end of the mapped heap area */
static uint64_t pages_returned;  /* pages given back by shrink() (step 38) */

/* Step 38: when the end of the heap is free, give the pages back. */
#define KEEP_FREE   (16 * 1024)       /* keep this much free at the end, for the next kmalloc */
#define SHRINK_AT   (64 * 1024)       /* but only bother once 64 KiB more is free */
#define BATCH_PAGES 64                /* unmap, shoot down and free this many at a time */

/* Map one more page at the end of the heap. Returns false if out of memory. */
static bool grow_one_page(void) {
    if (heap_end + PAGE_SIZE > HEAP_START + HEAP_MAX) return false;
    uint64_t frame = pmm_alloc();
    if (frame == 0) return false;
    vmm_map(heap_end, frame, PTE_WRITABLE | PTE_NO_EXECUTE);
    heap_end += PAGE_SIZE;
    return true;
}

void heap_init(void) {
    heap_end = HEAP_START;
    grow_one_page();
    first = (struct block *)HEAP_START;
    first->size = PAGE_SIZE - HEADER_SIZE;
    first->free = true;
    first->next = NULL;
    kprintf("Heap: starts at %p\n", (void *)HEAP_START);
}

/* If a free block is much bigger than needed, cut the rest off as a new free block. */
static void split(struct block *b, size_t size) {
    if (b->size >= size + MIN_SPLIT) {
        struct block *rest = (struct block *)((uint8_t *)b + HEADER_SIZE + size);
        rest->size = b->size - size - HEADER_SIZE;
        rest->free = true;
        rest->next = b->next;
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
            last->next = b;
        }
    }
}

static void *heap_alloc(size_t size) {
    lock_acquire(&heap_lock);
    void *result = kmalloc_unlocked(size);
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
        for (int i = 0; i < n; i++) pmm_free(frames[i]);
        pages_returned += n;
    }
}

void heap_stats(uint64_t *mapped, uint64_t *returned) {
    lock_acquire(&heap_lock);
    *mapped = heap_end - HEAP_START;
    *returned = pages_returned;
    lock_release(&heap_lock);
}

static void heap_free(void *pointer) {
    lock_acquire(&heap_lock);
    struct block *b = (struct block *)((uint8_t *)pointer - HEADER_SIZE);
    b->free = true;

    /* Merge neighbouring free blocks so the heap does not break into crumbs. */
    for (struct block *x = first; x != NULL; x = x->next) {
        while (x->free && x->next != NULL && x->next->free) {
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
   HHDM, so kfree tells them from heap blocks by their address. A page
   starts with a header that says which class it holds. Slab pages are
   not given back to the PMM: a class keeps what it needed at its peak. */

#define SLAB_CLASSES     7          /* 16, 32, 64, 128, 256, 512, 1024 */
#define SLAB_MIN_SHIFT   4
#define SLAB_MAX_SIZE    1024
#define SLAB_HEADER      64         /* keeps objects 16-byte aligned */
#define MAGAZINE_SIZE    32         /* free objects each CPU keeps per class */
#define MAGAZINE_BATCH   16         /* moved to or from the shared list at once */
#define SLAB_MAGIC       0x51AB51AB

struct slab_page {
    uint32_t magic;
    uint32_t class_index;
};

struct free_object {
    struct free_object *next;
};

struct slab_class {
    struct lock lock;
    struct free_object *free;       /* the shared free list */
    uint64_t pages;                 /* pages it has taken from the PMM */
    uint64_t allocs, frees;         /* counted with atomics */
    uint64_t refills;               /* trips to the shared list */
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

/* Cut a new page into objects for class c and put them on its free list.
   Holds the class lock. */
static bool slab_grow(struct slab_class *k, int c) {
    uint64_t frame = pmm_alloc();
    if (frame == 0) return false;
    uint8_t *page = phys_to_virt(frame);
    struct slab_page *header = (struct slab_page *)page;
    header->magic = SLAB_MAGIC;
    header->class_index = (uint32_t)c;
    size_t size = class_size(c);
    for (size_t offset = SLAB_HEADER; offset + size <= PAGE_SIZE; offset += size) {
        struct free_object *o = (struct free_object *)(page + offset);
        o->next = k->free;
        k->free = o;
    }
    k->pages++;
    return true;
}

/* Fill this CPU's magazine from the shared list: up to a batch. */
static void magazine_refill(struct magazine *m, int c) {
    struct slab_class *k = &classes[c];
    lock_acquire(&k->lock);
    k->refills++;
    while (m->count < MAGAZINE_BATCH) {
        if (k->free == NULL && !slab_grow(k, c)) break;
        struct free_object *o = k->free;
        k->free = o->next;
        m->objects[m->count++] = o;
    }
    lock_release(&k->lock);
}

/* Give a batch from this CPU's full magazine back to the shared list. */
static void magazine_drain(struct magazine *m, int c) {
    struct slab_class *k = &classes[c];
    lock_acquire(&k->lock);
    while (m->count > MAGAZINE_SIZE - MAGAZINE_BATCH) {
        struct free_object *o = m->objects[--m->count];
        o->next = k->free;
        k->free = o;
    }
    lock_release(&k->lock);
}

static void *slab_alloc(int c) {
    /* Interrupts off: we cannot move to another CPU, and an interrupt
       handler on this CPU cannot use the magazine halfway through. */
    uint64_t flags = interrupts_off();
    struct magazine *m = &magazines[cpu_current()->index][c];
    if (m->count == 0) magazine_refill(m, c);
    void *object = m->count ? m->objects[--m->count] : NULL;
    interrupts_restore(flags);
    if (object) __atomic_add_fetch(&classes[c].allocs, 1, __ATOMIC_RELAXED);
    return object;
}

static void slab_free(void *pointer) {
    struct slab_page *header = (struct slab_page *)((uint64_t)pointer & ~(uint64_t)(PAGE_SIZE - 1));
    if (header->magic != SLAB_MAGIC || header->class_index >= SLAB_CLASSES) {
        kprintf("kfree: %p is not from kmalloc\n", pointer);
        return;
    }
    int c = (int)header->class_index;
    __atomic_add_fetch(&classes[c].frees, 1, __ATOMIC_RELAXED);
    uint64_t flags = interrupts_off();
    struct magazine *m = &magazines[cpu_current()->index][c];
    if (m->count == MAGAZINE_SIZE) magazine_drain(m, c);
    m->objects[m->count++] = pointer;
    interrupts_restore(flags);
}

void *kmalloc(size_t size) {
    if (size == 0) return NULL;
    if (slab_on && size <= SLAB_MAX_SIZE) {
        void *object = slab_alloc(class_for(size));
        if (object) return object;
    }
    return heap_alloc(size);
}

void kfree(void *pointer) {
    if (pointer == NULL) return;
    if (is_slab_object(pointer)) slab_free(pointer);
    else heap_free(pointer);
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
    kprintf("    size  pages      in use      allocs   shared-list trips\n");
    for (int c = 0; c < SLAB_CLASSES; c++) {
        struct slab_class *k = &classes[c];
        uint64_t allocs = __atomic_load_n(&k->allocs, __ATOMIC_RELAXED);
        uint64_t frees = __atomic_load_n(&k->frees, __ATOMIC_RELAXED);
        kprintf("  %6lu  %5lu  %10lu  %10lu  %10lu\n", (uint64_t)class_size(c), k->pages,
                allocs - frees, allocs, k->refills);
    }
}
