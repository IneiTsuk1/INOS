#include <stdint.h>
#include <stdbool.h>
#include "heap.h"
#include "heap_internal.h"
#include "heapdebug.h"
#include "memory.h"
#include "pmm.h"
#include "vmm.h"
#include "print.h"
#include "lock.h"
#include "tlb.h"

/* The first-fit heap: one list of blocks in one growing area. kmalloc uses it
   only while the slab caches are off, to compare the two. */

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

void firstfit_init(void) {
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

static void *alloc_unlocked(size_t size) {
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

void *firstfit_alloc(size_t size) {
    lock_acquire(&heap_lock);
    void *result = alloc_unlocked(size);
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

void firstfit_free(void *pointer, uint64_t caller) {
    uint64_t address = (uint64_t)pointer;
    lock_acquire(&heap_lock);
    struct block *b = (struct block *)(address - HEADER_SIZE);
    bool ok = address >= HEAP_START + HEADER_SIZE && address < heap_end && address % 16 == 0 &&
              b->magic == block_magic(b);
    if (!ok || b->free) {
        lock_release(&heap_lock);
        heap_bad_free(ok ? HEAP_DOUBLE_FREE : HEAP_INVALID_FREE, pointer, caller);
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

/* The blocks of the first-fit heap must follow each other to its end. */
bool firstfit_ok(uint64_t *bad) {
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
