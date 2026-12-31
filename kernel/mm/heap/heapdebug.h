#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Finding out who breaks the kernel heap (docs/testing.md).

   Always on, because they cost next to nothing (slab.c, firstfit.c): a double free or
   a free of something that kmalloc never gave is refused and reported, and
   so is a free list that was written over.

   With "heapdebug" on the kernel's command line every allocation also gets:

   - a canary before and after it, checked when it is freed and by `heap
     check`; above 992 bytes the pages around it are unmapped instead;
   - a record of who asked for it, how big it is and when (`heap top`, and
     `heap leaks` for what was never given back);
   - a fill of 0xA5 when it is new, so that nothing relies on zeros;
   - when it is freed, a fill of 0x6B and a wait in quarantine before anyone
     gets it again: a write to it meanwhile is found. Above 992 bytes its
     pages are unmapped at once, and any use of it is a page fault. */

enum heap_error_kind {
    HEAP_INVALID_FREE,          /* not the start of an allocation            */
    HEAP_DOUBLE_FREE,
    HEAP_OVERRUN,               /* a canary after the allocation has changed */
    HEAP_UNDERRUN,              /* one before it                             */
    HEAP_USE_AFTER_FREE,        /* written to after kfree                    */
    HEAP_CORRUPT,               /* the allocator's own lists are damaged     */
};

/* One mistake. What is not known is 0. */
struct heap_error {
    enum heap_error_kind kind;
    uint64_t address;           /* the allocation, or what was given to kfree */
    uint64_t found_by;          /* the call to kfree or kmalloc that found it */
    int64_t offset;             /* the first wrong byte, from `address`       */
    uint64_t size;
    uint64_t allocated_by, freed_by;    /* return addresses */
    uint64_t inside;            /* invalid free: the allocation it points into */
    int thread;                 /* who was running when it was found           */
    char thread_name[16];
};

/* Count it, and print it as soon as that is safe: at once, or, if this is
   inside kprintf itself, from a later kmalloc. Hold no heap lock. */
void heap_report(const struct heap_error *e);
void heap_report_pending(void);

/* How many there have been, the last one, and (for `heap test`, which makes
   them on purpose) take `n` off the count. */
uint64_t heap_error_count(void);
struct heap_error heap_last_error(void);
void heap_errors_expected(uint64_t n);

/* ---- The debug mode ------------------------------------------------------- */

/* Set once, by heap_init: an allocation made before it could not be freed. */
extern bool heapdebug_on;

void heapdebug_init(void);
/* kmalloc and kfree in debug mode; `caller` is who called them. `pages`: from
   vmalloc, whatever the size. */
void *heapdebug_alloc(size_t size, uint64_t caller, bool pages);
void heapdebug_free(void *pointer, uint64_t caller);

/* Look at every canary and all of the quarantine now. How many are wrong
   (each is reported once). */
uint64_t heapdebug_check(void);

/* Let the quarantine go. */
void heapdebug_flush(void);

struct heapdebug_stats {
    uint64_t live, live_bytes;          /* allocated now                     */
    uint64_t peak_bytes;
    uint64_t made;                      /* since boot; also the number the
                                           next allocation gets              */
    uint64_t quarantined, quarantined_bytes;
    uint64_t record_pages;              /* pages the records take            */
};
void heapdebug_get_stats(struct heapdebug_stats *out);

/* The allocations not yet freed, by the call that made them. */
struct heap_site {
    uint64_t caller;                    /* return address after the call to kmalloc */
    uint64_t count, bytes;
    uint64_t oldest_tick;
};
/* Only those numbered `since` or later (0: all). The biggest first; up to
   `max`. Returns how many. */
int heapdebug_sites(uint64_t since, struct heap_site *out, int max);

/* Print what is known of the memory at `address`: whose it is, or was. False
   if nothing is. */
bool heapdebug_describe(uint64_t address);

/* "function+0x12" for a return address, or the address (heaptest.c, commands). */
void heap_print_caller(const char *label, uint64_t address);

/* heaptest.c: make each mistake on purpose, and see that it is found. */
bool heap_selftest(void);
