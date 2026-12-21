/* malloc: boundary tags and size-class bins, on the heap that SYS_MEMORY
   gives (a range that can only grow or shrink at its end).

   Every block starts with an 8-byte header: its size (a multiple of 16)
   and two flag bits, "in use" and "the block before is in use". A free
   block also keeps its size at its end (the footer), so the block after
   it can find it and merge with it, and two links in its bin's list.
   The heap ends with a 0-sized "in use" header, so nothing merges past it.

   Bins hold free blocks by size class: exact 16-byte steps up to 512
   bytes (any block in the bin fits, so a small malloc is a list pop),
   then a bin per power of two (first fit within the bin). */
#include "libc.h"

#define USED       1ull
#define PREV_USED  2ull
#define MIN_BLOCK  32                       /* header, two links, footer */
#define SMALL_BINS 32                       /* 16, 32, ... 512 bytes */
#define BINS       (SMALL_BINS + 48)
#define GROW_PAGES 16                       /* take at least 64 KiB at a time */

struct block {
    uint64_t header;
    struct block *next, *prev;              /* only while free */
};

static struct block *bins[BINS];
static char *heap_start;                    /* where brk put the heap */
static uint64_t heap_pages;
static struct block *end_marker;            /* the 0-sized header at the end */
static uint64_t bytes_in_use, blocks_in_use;

static inline uint64_t size_of(struct block *b) { return b->header & ~15ull; }
static inline struct block *after(struct block *b) { return (struct block *)((char *)b + size_of(b)); }
static inline void set_footer(struct block *b) {
    *(uint64_t *)((char *)b + size_of(b) - 8) = size_of(b);
}

static int bin_for(uint64_t size) {
    if (size <= 16 * SMALL_BINS) return (int)(size / 16) - 1;
    int log = 63 - __builtin_clzll(size);           /* 9 for 512..1023 */
    int bin = SMALL_BINS + log - 9;
    return bin < BINS ? bin : BINS - 1;
}

static void bin_add(struct block *b) {
    int i = bin_for(size_of(b));
    b->prev = NULL;
    b->next = bins[i];
    if (bins[i]) bins[i]->prev = b;
    bins[i] = b;
}

static void bin_remove(struct block *b) {
    if (b->prev) b->prev->next = b->next;
    else bins[bin_for(size_of(b))] = b->next;
    if (b->next) b->next->prev = b->prev;
}

/* Make free block b (not in a bin) into one with neighbours merged, and bin it. */
static void release(struct block *b) {
    struct block *next = after(b);
    if (!(next->header & USED)) {                   /* merge with the next */
        bin_remove(next);
        b->header += size_of(next);
    }
    if (!(b->header & PREV_USED)) {                 /* and with the one before */
        uint64_t prev_size = *(uint64_t *)((char *)b - 8);
        struct block *prev = (struct block *)((char *)b - prev_size);
        bin_remove(prev);
        prev->header += size_of(b);
        b = prev;
    }
    set_footer(b);
    after(b)->header &= ~PREV_USED;
    bin_add(b);
}

/* Ask the kernel for at least `need` more bytes, as one free block at the end. */
static bool grow(uint64_t need) {
    uint64_t pages = (need + 4095) / 4096;
    if (pages < GROW_PAGES) pages = GROW_PAGES;
    if (heap_pages == 0) pages++;                   /* room for the first header */
    char *start = sbrk((intptr_t)(pages * 4096));
    if (start == (char *)-1) return false;
    if (heap_pages == 0) {
        heap_start = start;
        /* Payloads must be 16-aligned: headers sit 8 bytes before. */
        end_marker = (struct block *)(start + 8);
        end_marker->header = USED | PREV_USED;
    }
    heap_pages += pages;
    /* The old end marker becomes the new block's header. */
    struct block *b = end_marker;
    uint64_t size = (uint64_t)(heap_start + heap_pages * 4096 - 8) - (uint64_t)b;
    size &= ~15ull;
    b->header = size | (b->header & PREV_USED);
    end_marker = after(b);
    end_marker->header = USED;                      /* before it: free */
    release(b);
    return true;
}

static void *malloc_locked(size_t n) {
    if (n > (1ull << 40)) return NULL;
    uint64_t need = (n + 8 + 15) & ~15ull;
    if (need < MIN_BLOCK) need = MIN_BLOCK;
    struct block *b = NULL;
    for (;;) {
        int i = bin_for(need);
        if (i < SMALL_BINS && bins[i]) {
            b = bins[i];                            /* an exact fit */
        } else {
            for (; i < BINS && b == NULL; i++) {
                for (struct block *c = bins[i]; c; c = c->next) {
                    if (size_of(c) >= need) {
                        b = c;
                        break;
                    }
                }
            }
        }
        if (b) break;
        if (!grow(need)) return NULL;
    }
    bin_remove(b);
    uint64_t size = size_of(b);
    if (size - need >= MIN_BLOCK) {                 /* split: the rest stays free */
        b->header = need | (b->header & PREV_USED);
        struct block *rest = after(b);
        rest->header = (size - need) | PREV_USED;
        set_footer(rest);
        bin_add(rest);
    }
    b->header |= USED;
    after(b)->header |= PREV_USED;
    bytes_in_use += size_of(b);
    blocks_in_use++;
    return (char *)b + 8;
}

static void free_locked(void *p) {
    if (p == NULL) return;
    struct block *b = (struct block *)((char *)p - 8);
    if (!(b->header & USED)) {
        print_error("free: not an allocated block (double free?)\n");
        abort();
    }
    bytes_in_use -= size_of(b);
    blocks_in_use--;
    b->header &= ~USED;
    release(b);
}

void *calloc(size_t count, size_t size) {
    if (size && count > (size_t)-1 / size) return NULL;
    void *p = malloc(count * size);
    if (p) memset(p, 0, count * size);
    return p;
}

static void *realloc_locked(void *p, size_t n) {
    if (p == NULL) return malloc_locked(n);
    if (n == 0) {
        free_locked(p);
        return NULL;
    }
    struct block *b = (struct block *)((char *)p - 8);
    uint64_t need = (n + 8 + 15) & ~15ull;
    if (need < MIN_BLOCK) need = MIN_BLOCK;
    if (size_of(b) >= need) return p;               /* it fits already */
    /* Grow in place into a free block after it? */
    struct block *next = after(b);
    if (!(next->header & USED) && size_of(b) + size_of(next) >= need) {
        bin_remove(next);
        bytes_in_use += size_of(next);
        b->header += size_of(next);
        after(b)->header |= PREV_USED;
        return p;
    }
    void *q = malloc_locked(n);
    if (q == NULL) return NULL;
    memcpy(q, p, size_of(b) - 8);
    free_locked(p);
    return q;
}

/* Threads share the heap: one at a time (pthread.h). Uncontended, the
   lock is one atomic instruction each way. */
static pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;

void *malloc(size_t n) {
    pthread_mutex_lock(&heap_lock);
    void *p = malloc_locked(n);
    pthread_mutex_unlock(&heap_lock);
    return p;
}

void free(void *p) {
    if (p == NULL) return;
    pthread_mutex_lock(&heap_lock);
    free_locked(p);
    pthread_mutex_unlock(&heap_lock);
}

void *realloc(void *p, size_t n) {
    pthread_mutex_lock(&heap_lock);
    void *q = realloc_locked(p, n);
    pthread_mutex_unlock(&heap_lock);
    return q;
}

void malloc_stats(struct malloc_stats *out) {
    out->in_use = bytes_in_use;
    out->blocks = blocks_in_use;
    out->heap_bytes = heap_pages * 4096;
}
