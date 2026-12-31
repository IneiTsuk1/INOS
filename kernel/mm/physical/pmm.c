/* The physical page allocator: a buddy allocator, with a bitmap for the
   memory that is never ours to hand out.

   Free memory is kept in blocks of 2^order pages (order 0 to MAX_ORDER),
   each block aligned to its own size, with a free list per order. The
   lists are threaded through the free pages themselves (reached through
   the direct map), so they cost no memory.

   Allocation takes the first block on the list of the order asked for. If
   that list is empty it takes a bigger block and splits it in halves (two
   "buddies"), keeping one half and putting the other on the list one
   order down, until the block is the right size.

   Freeing finds the block's buddy by flipping one bit of its page number
   (frame ^ (1 << order)). If the buddy is free and whole (the head of a
   free block of the same order), the two merge into one block an order
   up, and the same is tried again there.

   Per page, besides the bitmap bit, one byte (`state`) says what the page
   is now: the head of a free block of some order, a page inside a free
   block, or in use. That is all a merge has to look at, and it catches a
   double free. Another byte says what the page is used for (its owner, see
   pmm.h), and four count who else has it. For 256 MiB of RAM that is 384 KiB,
   and an 8 KiB bitmap.

   Single pages, by far the most common request, go through a small cache
   on each CPU first (like the slab magazines in slab.c): most pmm_alloc_page
   and pmm_free_page calls touch only their own CPU's cache, and the shared
   lock is taken once per batch of pages.

   One zone covers all of memory now. The zone keeps its own lists and
   lock, so a NUMA machine could have one per node later. */
#include <stdbool.h>
#include "pmm.h"
#include "cpu.h"
#include "lock.h"
#include "memory.h"
#include "print.h"
#include "smpcall.h"
#include "string.h"
#include "panic.h"

#define STATE_IN_USE  0x80          /* allocated, or reserved           */
#define STATE_INSIDE  0x81          /* inside a free block, not its head */
#define STATE_CACHED  0x82          /* free, in a CPU's page cache       */
/* 0 .. MAX_ORDER: the head of a free block of that order. */

/* A free block's first page holds its list links. */
struct free_block {
    struct free_block *next, *prev;
};

struct zone {
    struct lock lock;
    uint64_t first_frame, end_frame;            /* the frames it covers */
    struct free_block *lists[MAX_ORDER + 1];
    uint64_t blocks[MAX_ORDER + 1];             /* blocks on each list  */
};

/* Each CPU's cache of single pages. Only its own CPU touches it, with
   interrupts off, so it needs no lock: a big allocation that finds
   nothing asks every CPU to empty its own (an IPI, smpcall.c). */
#define CACHE_SIZE  64
#define CACHE_BATCH 16
#define BATCH_ORDER 4               /* 2^4 = CACHE_BATCH */
struct page_cache {
    int count;
    uint64_t frames[CACHE_SIZE];
    /* Frames this CPU gave to each owner, less those it took back: another
       CPU may free what this one allocated, so only the sum over all CPUs
       means something. */
    int64_t owned[PAGE_OWNERS];
};

static struct zone zone;
LOCK_STATS(pmm_zone, &zone.lock, "pmm zone");
static struct page_cache caches[MAX_CPUS];
static uint8_t *state;              /* one byte per frame (see above)       */
static uint64_t *reserved;          /* one bit per frame: never ours to use */
static uint8_t *owners;             /* per frame: its enum page_owner           */
static uint32_t *sharers;           /* per frame: how many more have it (fork, shared memory) */
static uint64_t total_frames;
static uint64_t free_frames;        /* free pages: in lists and in caches   */
static uint64_t reserved_frames;
static uint64_t metadata_bytes;

static bool is_reserved(uint64_t frame) {
    return reserved[frame / 64] & (1ull << (frame % 64));
}

static void set_reserved(uint64_t frame) {
    reserved[frame / 64] |= 1ull << (frame % 64);
}

static void clear_reserved(uint64_t frame) {
    reserved[frame / 64] &= ~(1ull << (frame % 64));
}

/* With interrupts off: note that `count` frames from `frame` on go from one
   owner to another. */
static void change_owner(uint64_t frame, uint64_t count, enum page_owner owner) {
    int64_t *owned = caches[cpu_current()->index].owned;
    for (uint64_t i = 0; i < count; i++) {
        __atomic_store_n(&owned[owners[frame + i]], owned[owners[frame + i]] - 1, __ATOMIC_RELAXED);
        owners[frame + i] = (uint8_t)owner;
    }
    __atomic_store_n(&owned[owner], owned[owner] + (int64_t)count, __ATOMIC_RELAXED);
}

static void change_owner_safely(uint64_t frame, uint64_t count, enum page_owner owner) {
    uint64_t flags = interrupts_off();
    change_owner(frame, count, owner);
    interrupts_restore(flags);
}

static struct free_block *block_at(uint64_t frame) {
    return phys_to_virt(frame * PAGE_SIZE);
}

static uint64_t frame_of(struct free_block *b) {
    return ((uint64_t)b - hhdm_offset) / PAGE_SIZE;
}

/* Put a free block on its order's list (with the zone lock held). */
static void list_push(struct zone *z, uint64_t frame, int order) {
    struct free_block *b = block_at(frame);
    b->prev = NULL;
    b->next = z->lists[order];
    if (b->next) b->next->prev = b;
    z->lists[order] = b;
    z->blocks[order]++;
    state[frame] = (uint8_t)order;
}

static void list_remove(struct zone *z, uint64_t frame, int order) {
    struct free_block *b = block_at(frame);
    if (b->prev) b->prev->next = b->next;
    else z->lists[order] = b->next;
    if (b->next) b->next->prev = b->prev;
    z->blocks[order]--;
    state[frame] = STATE_INSIDE;
}

/* Take a block of 2^order pages from the zone, or 0 frames if none. Its
   pages are marked in use. (With the zone lock held.) */
static bool buddy_alloc(struct zone *z, int order, uint64_t *out) {
    int found = order;
    while (found <= MAX_ORDER && z->lists[found] == NULL) found++;
    if (found > MAX_ORDER) return false;
    uint64_t frame = frame_of(z->lists[found]);
    list_remove(z, frame, found);
    /* Split down to the size asked for: the upper half of each split
       goes back on the list one order down. */
    while (found > order) {
        found--;
        list_push(z, frame + (1ull << found), found);
    }
    for (uint64_t i = 0; i < (1ull << order); i++) state[frame + i] = STATE_IN_USE;
    *out = frame;
    return true;
}

/* Give a block back, merging it with its buddy as far as it goes. Its
   pages must be marked in use (or cached). (With the zone lock held.) */
static void buddy_free(struct zone *z, uint64_t frame, int order) {
    for (uint64_t i = 0; i < (1ull << order); i++) state[frame + i] = STATE_INSIDE;
    while (order < MAX_ORDER) {
        uint64_t buddy = frame ^ (1ull << order);
        if (buddy < z->first_frame || buddy >= z->end_frame || is_reserved(buddy) ||
            state[buddy] != order) {
            break;                              /* not free, or not whole */
        }
        list_remove(z, buddy, order);
        frame &= ~(1ull << order);              /* the merged block starts at the lower one */
        order++;
    }
    list_push(z, frame, order);
}

/* ---- Setting up ----------------------------------------------------------- */

/* Give the frames in [start, end) to the zone as the biggest aligned
   blocks that fit (they merge with free neighbours as usual). Their state
   must be "in use". (With the zone lock held, or before other CPUs run.) */
static void release_range(struct zone *z, uint64_t start, uint64_t end) {
    while (start < end) {
        int order = MAX_ORDER;
        while (order > 0 && ((start & ((1ull << order) - 1)) || start + (1ull << order) > end)) {
            order--;
        }
        buddy_free(z, start, order);
        start += 1ull << order;
    }
}

static void free_range(uint64_t start, uint64_t end) {
    for (uint64_t f = start; f < end; f++) state[f] = STATE_IN_USE;
    change_owner_safely(start, end - start, PAGE_FREE);
    release_range(&zone, start, end);
    free_frames += end - start;
}

void pmm_init(struct limine_memmap_response *memmap) {
    /* 1. The highest usable address decides how many frames we describe. */
    uint64_t highest = 0;
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        if (e->type == LIMINE_MEMMAP_USABLE && e->base + e->length > highest) {
            highest = e->base + e->length;
        }
    }
    total_frames = highest / PAGE_SIZE;
    uint64_t bitmap_bytes = (total_frames + 63) / 64 * 8;
    /* The bitmap, a 32-bit share count, a state byte and an owner byte per
       frame: 6 bytes and a bit for 4 KiB. */
    metadata_bytes = bitmap_bytes + (sizeof(*sharers) + 2) * total_frames;

    /* 2. A usable region big enough for the bitmap and the state bytes. */
    uint64_t meta_phys = 0;
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        if (e->type == LIMINE_MEMMAP_USABLE && e->length >= metadata_bytes && e->base > 0) {
            meta_phys = e->base;
            break;
        }
    }
    if (meta_phys == 0) {
        panic("PMM: no room for the allocator's tables");
    }
    reserved = phys_to_virt(meta_phys);
    sharers = (uint32_t *)((uint8_t *)reserved + bitmap_bytes);
    state = (uint8_t *)(sharers + total_frames);
    owners = state + total_frames;
    memset(sharers, 0, sizeof(*sharers) * total_frames);
    memset(owners, PAGE_RESERVED, total_frames);
    caches[cpu_current()->index].owned[PAGE_RESERVED] = (int64_t)total_frames;

    /* 3. Everything starts reserved and in use; usable RAM is then let go,
       except for the tables themselves and frame 0 (so that 0 can mean
       "no memory"). */
    memset(reserved, 0xFF, bitmap_bytes);
    memset(state, STATE_IN_USE, total_frames);
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        if (e->type != LIMINE_MEMMAP_USABLE) continue;
        for (uint64_t a = align_up(e->base); a + PAGE_SIZE <= e->base + e->length; a += PAGE_SIZE) {
            clear_reserved(a / PAGE_SIZE);
        }
    }
    for (uint64_t a = meta_phys; a < meta_phys + metadata_bytes; a += PAGE_SIZE) {
        set_reserved(a / PAGE_SIZE);
    }
    set_reserved(0);

    /* 4. Hand every run of unreserved frames to the buddy lists. */
    zone.first_frame = 0;
    zone.end_frame = total_frames;
    uint64_t run = 0;
    bool in_run = false;
    for (uint64_t f = 0; f <= total_frames; f++) {
        bool usable = f < total_frames && !is_reserved(f);
        if (usable && !in_run) {
            run = f;
            in_run = true;
        } else if (!usable && in_run) {
            free_range(run, f);
            in_run = false;
        }
        if (f < total_frames && !usable) reserved_frames++;
    }

    kprintf("PMM: %lu frames free (%lu MiB) in buddy lists up to %lu KiB blocks; "
            "tables %lu KiB\n", free_frames, free_frames * PAGE_SIZE / (1024 * 1024),
            (PAGE_SIZE << MAX_ORDER) / 1024, (metadata_bytes + 1023) / 1024);
}

/* ---- Allocating ------------------------------------------------------------ */

static bool frame_ok(uint64_t phys, int order) {
    uint64_t frame = phys / PAGE_SIZE;
    return phys != 0 && phys % PAGE_SIZE == 0 && frame < total_frames &&
           (frame & ((1ull << order) - 1)) == 0 && frame + (1ull << order) <= total_frames;
}

/* Move up to `n` pages from the zone into a cache (interrupts off). */
static void cache_refill(struct page_cache *c, int n) {
    lock_acquire(&zone.lock);
    /* One block of CACHE_BATCH pages if there is one: a single list
       operation, and none of its pages is touched. */
    uint64_t first;
    if (n == CACHE_BATCH && c->count + CACHE_BATCH <= CACHE_SIZE &&
        buddy_alloc(&zone, BATCH_ORDER, &first)) {
        for (int i = CACHE_BATCH - 1; i >= 0; i--) {   /* lowest frame on top */
            state[first + i] = STATE_CACHED;
            c->frames[c->count++] = first + i;
        }
        lock_release(&zone.lock);
        return;
    }
    while (n-- > 0 && c->count < CACHE_SIZE) {
        uint64_t frame;
        if (!buddy_alloc(&zone, 0, &frame)) break;
        state[frame] = STATE_CACHED;
        c->frames[c->count++] = frame;
    }
    lock_release(&zone.lock);
}

/* Give `n` pages from a cache back to the zone (interrupts off). */
static void cache_drain(struct page_cache *c, int n) {
    lock_acquire(&zone.lock);
    while (n-- > 0 && c->count > 0) buddy_free(&zone, c->frames[--c->count], 0);
    lock_release(&zone.lock);
}

uint64_t pmm_alloc_page_for(enum page_owner owner) {
    uint64_t flags = interrupts_off();          /* stay on this CPU, alone */
    struct page_cache *c = &caches[cpu_current()->index];
    if (c->count == 0) cache_refill(c, CACHE_BATCH);
    uint64_t frame = 0;
    if (c->count > 0) {
        frame = c->frames[--c->count];
        state[frame] = STATE_IN_USE;
        change_owner(frame, 1, owner);
        __atomic_sub_fetch(&free_frames, 1, __ATOMIC_RELAXED);
    }
    interrupts_restore(flags);
    if (frame == 0) {                           /* the other CPUs' caches */
        frame = pmm_alloc_pages(0) / PAGE_SIZE;
        if (frame) change_owner_safely(frame, 1, owner);
    }
    return frame * PAGE_SIZE;
}

uint64_t pmm_alloc_page(void) {
    return pmm_alloc_page_for(PAGE_KERNEL);
}

void pmm_free_page(uint64_t phys) {
    uint64_t frame = phys / PAGE_SIZE;
    if (!frame_ok(phys, 0) || is_reserved(frame) || state[frame] != STATE_IN_USE) {
        kprintf("PMM: bad free of %p\n", (void *)phys);
        return;
    }
    if (pmm_page_shared(phys)) {
        kprintf("PMM: %p is freed, but others still have it: kept\n", (void *)phys);
        return;
    }
    uint64_t flags = interrupts_off();
    change_owner(frame, 1, PAGE_FREE);
    struct page_cache *c = &caches[cpu_current()->index];
    if (c->count == CACHE_SIZE) cache_drain(c, CACHE_BATCH);
    state[frame] = STATE_CACHED;
    c->frames[c->count++] = frame;
    __atomic_add_fetch(&free_frames, 1, __ATOMIC_RELAXED);
    interrupts_restore(flags);
}

/* ---- What a page is for ----------------------------------------------------- */

const char *pmm_owner_name(enum page_owner owner) {
    static const char *const names[PAGE_OWNERS] = {
        [PAGE_FREE] = "free", [PAGE_RESERVED] = "reserved", [PAGE_KERNEL] = "kernel",
        [PAGE_TABLE] = "tables", [PAGE_HEAP] = "heap", [PAGE_STACK] = "stacks",
        [PAGE_DMA] = "devices", [PAGE_MODULE] = "modules", [PAGE_USER] = "programs", [PAGE_FILE] = "files",
        [PAGE_SHARED] = "shared", [PAGE_GRAPHICS] = "graphics",
    };
    return (unsigned)owner < PAGE_OWNERS ? names[owner] : "?";
}

void pmm_set_owner(uint64_t phys, uint64_t count, enum page_owner owner) {
    uint64_t frame = phys / PAGE_SIZE;
    bool bad = !frame_ok(phys, 0) || count > total_frames - frame || owner <= PAGE_RESERVED || owner >= PAGE_OWNERS;
    for (uint64_t i = 0; !bad && i < count; i++) {
        if (is_reserved(frame + i) || state[frame + i] != STATE_IN_USE) bad = true;
    }
    if (bad) {
        kprintf("PMM: bad owner %d for %p (%lu pages)\n", (int)owner, (void *)phys, count);
        return;
    }
    change_owner_safely(frame, count, owner);
}

enum page_owner pmm_owner(uint64_t phys) {
    uint64_t frame = phys / PAGE_SIZE;
    return frame < total_frames ? (enum page_owner)__atomic_load_n(&owners[frame], __ATOMIC_RELAXED) : PAGE_RESERVED;
}

void pmm_count_owners(uint64_t owned[PAGE_OWNERS]) {
    memset(owned, 0, PAGE_OWNERS * sizeof(owned[0]));
    for (uint64_t f = 0; f < total_frames; f++) owned[pmm_owner(f * PAGE_SIZE)]++;
}

/* ---- Shared pages (copy-on-write) ----------------------------------------- */

/* A count that gets this far stays there: the page is then never freed, which
   is better than freed while someone has it. */
#define SHARERS_STUCK 0x80000000u

void pmm_page_share(uint64_t phys) {
    uint64_t frame = phys / PAGE_SIZE;
    if (frame >= total_frames || is_reserved(frame) || state[frame] != STATE_IN_USE) {
        kprintf("PMM: %p is shared, but nobody has it\n", (void *)phys);
        return;
    }
    if (__atomic_add_fetch(&sharers[frame], 1, __ATOMIC_ACQ_REL) >= SHARERS_STUCK) {
        __atomic_store_n(&sharers[frame], SHARERS_STUCK, __ATOMIC_RELEASE);
    }
}

bool pmm_page_shared(uint64_t phys) {
    return __atomic_load_n(&sharers[phys / PAGE_SIZE], __ATOMIC_ACQUIRE) != 0;
}

void pmm_page_put(uint64_t phys) {
    uint32_t *count = &sharers[phys / PAGE_SIZE];
    uint32_t old = __atomic_load_n(count, __ATOMIC_ACQUIRE);
    /* One fewer sharer, or, if it was the last, free it. A compare-and-swap:
       two address spaces letting go at once must not both see "1". */
    for (;;) {
        if (old == 0) {
            pmm_free_page(phys);
            return;
        }
        if (old >= SHARERS_STUCK) return;
        if (__atomic_compare_exchange_n(count, &old, old - 1, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            return;
        }
    }
}

/* Empty every CPU's cache into the zone: their pages may be the buddies
   a big block needs. */
static void drain_this_cpu(void *arg) {
    (void)arg;
    uint64_t flags = interrupts_off();
    struct page_cache *c = &caches[cpu_current()->index];
    cache_drain(c, c->count);
    interrupts_restore(flags);
}

static void drain_all_caches(void) {
    drain_this_cpu(NULL);
    if (cpu_count > 1) smp_call_others(drain_this_cpu, NULL);
}

uint64_t pmm_alloc_pages(int order) {
    if (order < 0 || order > MAX_ORDER) return 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        uint64_t frame;
        lock_acquire(&zone.lock);
        bool ok = buddy_alloc(&zone, order, &frame);
        lock_release(&zone.lock);
        if (ok) {
            change_owner_safely(frame, 1ull << order, PAGE_KERNEL);
            __atomic_sub_fetch(&free_frames, 1ull << order, __ATOMIC_RELAXED);
            return frame * PAGE_SIZE;
        }
        drain_all_caches();
    }
    return 0;
}

void pmm_free_pages(uint64_t phys, int order) {
    if (order == 0) {
        pmm_free_page(phys);
        return;
    }
    uint64_t frame = phys / PAGE_SIZE;
    bool bad = order < 0 || order > MAX_ORDER || !frame_ok(phys, order);
    for (uint64_t i = 0; !bad && i < (1ull << order); i++) {
        if (is_reserved(frame + i) || state[frame + i] != STATE_IN_USE || sharers[frame + i]) bad = true;
    }
    if (bad) {
        kprintf("PMM: bad free of %p (order %d)\n", (void *)phys, order);
        return;
    }
    change_owner_safely(frame, 1ull << order, PAGE_FREE);
    lock_acquire(&zone.lock);
    buddy_free(&zone, frame, order);
    lock_release(&zone.lock);
    __atomic_add_fetch(&free_frames, 1ull << order, __ATOMIC_RELAXED);
}

/* ---- Runs of any length ------------------------------------------------------ */

/* Smallest order whose block holds `count` pages, or MAX_ORDER + 1. */
static int order_for(uint64_t count) {
    int order = 0;
    while (order <= MAX_ORDER && (1ull << order) < count) order++;
    return order;
}

/* Take free `frame` out of the free block that holds it, putting the rest
   of that block back as smaller blocks. False if the frame is not free in
   the lists (cached, in use or reserved). (With the zone lock held.) */
static bool take_frame(struct zone *z, uint64_t frame) {
    if (is_reserved(frame)) return false;
    for (int order = 0; order <= MAX_ORDER; order++) {
        uint64_t head = frame & ~((1ull << order) - 1);
        if (state[head] != order) continue;
        /* `head` starts a free block of this order, so it covers `frame`. */
        list_remove(z, head, order);
        uint64_t end = head + (1ull << order);
        for (uint64_t f = head; f < end; f++) state[f] = STATE_IN_USE;
        release_range(z, head, frame);
        release_range(z, frame + 1, end);
        return true;
    }
    return false;
}

static bool frame_free_in_lists(uint64_t frame) {
    return !is_reserved(frame) && (state[frame] <= MAX_ORDER || state[frame] == STATE_INSIDE);
}

/* The slow way, for runs bigger than the biggest block: look for `count`
   free frames in a row, starting on an `align`-frame boundary, and carve
   them out of whatever blocks they are in. (With the zone lock held.) */
static bool carve_run(struct zone *z, uint64_t count, uint64_t align, uint64_t *out) {
    uint64_t first = (z->first_frame + align - 1) & ~(align - 1);
    while (first + count <= z->end_frame) {
        uint64_t i = 0;
        while (i < count && frame_free_in_lists(first + i)) i++;
        if (i < count) {
            /* frame first+i is taken: the next try starts after it */
            first = (first + i + 1 + align - 1) & ~(align - 1);
            continue;
        }
        for (i = 0; i < count; i++) {
            if (state[first + i] == STATE_IN_USE) continue;   /* came with an earlier block */
            if (!take_frame(z, first + i)) return false;    /* cannot happen: checked above */
        }
        *out = first;
        return true;
    }
    return false;
}

uint64_t pmm_alloc_contiguous(uint64_t count, uint64_t alignment) {
    if (alignment == 0) alignment = PAGE_SIZE;
    if (count == 0 || count > total_frames || (alignment & (alignment - 1)) != 0 ||
        alignment % PAGE_SIZE != 0) {
        return 0;
    }
    uint64_t align = alignment / PAGE_SIZE;
    int order = order_for(count);
    int align_order = order_for(align);
    if (align_order > order) order = align_order;

    if (order <= MAX_ORDER) {
        /* One buddy block, aligned to its size, with the pages past
           `count` given straight back. */
        uint64_t phys = pmm_alloc_pages(order);
        if (phys == 0) return 0;
        uint64_t frame = phys / PAGE_SIZE, size = 1ull << order;
        if (count < size) {
            change_owner_safely(frame + count, size - count, PAGE_FREE);
            lock_acquire(&zone.lock);
            release_range(&zone, frame + count, frame + size);
            lock_release(&zone.lock);
            __atomic_add_fetch(&free_frames, size - count, __ATOMIC_RELAXED);
        }
        return phys;
    }

    for (int attempt = 0; attempt < 2; attempt++) {
        uint64_t frame;
        lock_acquire(&zone.lock);
        bool ok = carve_run(&zone, count, align, &frame);
        lock_release(&zone.lock);
        if (ok) {
            change_owner_safely(frame, count, PAGE_KERNEL);
            __atomic_sub_fetch(&free_frames, count, __ATOMIC_RELAXED);
            return frame * PAGE_SIZE;
        }
        drain_all_caches();
    }
    return 0;
}

void pmm_free_contiguous(uint64_t phys, uint64_t count) {
    uint64_t frame = phys / PAGE_SIZE;
    bool bad = count == 0 || !frame_ok(phys, 0) || count > total_frames - frame;
    for (uint64_t i = 0; !bad && i < count; i++) {
        if (is_reserved(frame + i) || state[frame + i] != STATE_IN_USE || sharers[frame + i]) bad = true;
    }
    if (bad) {
        kprintf("PMM: bad free of %p (%lu pages)\n", (void *)phys, count);
        return;
    }
    change_owner_safely(frame, count, PAGE_FREE);
    lock_acquire(&zone.lock);
    release_range(&zone, frame, frame + count);
    lock_release(&zone.lock);
    __atomic_add_fetch(&free_frames, count, __ATOMIC_RELAXED);
}

uint64_t pmm_release_reserved(uint64_t start, uint64_t end) {
    uint64_t given = 0, last = end / PAGE_SIZE < total_frames ? end / PAGE_SIZE : total_frames;
    for (uint64_t f = start / PAGE_SIZE; f < last; f++) {
        if (f == 0 || !is_reserved(f)) continue;
        /* One at a time: each is in use until it is freed, as any page. */
        lock_acquire(&zone.lock);
        clear_reserved(f);
        state[f] = STATE_IN_USE;
        reserved_frames--;
        lock_release(&zone.lock);
        pmm_free_page(f * PAGE_SIZE);
        given++;
    }
    return given;
}

uint64_t pmm_free_frames(void) {
    return free_frames;
}

void pmm_get_stats(struct pmm_stats *out) {
    memset(out, 0, sizeof(*out));
    lock_acquire(&zone.lock);
    for (int o = 0; o <= MAX_ORDER; o++) out->blocks[o] = zone.blocks[o];
    lock_release(&zone.lock);
    for (int i = 0; i < MAX_CPUS; i++) {
        out->cached += (uint64_t)caches[i].count;
        for (int o = 0; o < PAGE_OWNERS; o++) {
            out->owned[o] += (uint64_t)__atomic_load_n(&caches[i].owned[o], __ATOMIC_RELAXED);
        }
    }
    out->free_frames = free_frames;
    out->total_frames = total_frames;
    out->reserved_frames = reserved_frames;
    out->metadata_bytes = metadata_bytes;
}
