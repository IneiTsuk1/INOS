#include <stdint.h>
#include <stdbool.h>
#include "heap.h"
#include "heap_internal.h"
#include "heapdebug.h"
#include "canary.h"
#include "cmdline.h"
#include "memory.h"

/* kmalloc and kfree: which allocator serves a request, and which one a
   pointer goes back to. The allocators themselves are in slab.c (up to
   1 KiB), vmalloc.c (whole pages) and firstfit.c (only with the slabs off). */

uint64_t heap_secret;

static bool slab_on = true;      /* slab_enable */

void heap_init(void) {
    heap_secret = canary_new();
    heap_secret |= heap_secret >> 56;           /* a canary's lowest byte is 0 */
    if (cmdline_has("heapdebug")) heapdebug_init();
    firstfit_init();
}

/* kfree got something it must not free: say so, and leave it alone. */
void heap_bad_free(enum heap_error_kind kind, const void *pointer, uint64_t caller) {
    struct heap_error e = { .kind = kind, .address = (uint64_t)pointer, .found_by = caller };
    heap_report(&e);
}

uint64_t heap_check(void) {
    uint64_t errors = 0, bad = 0;
    for (int c = 0; c <= SLAB_CLASSES; c++) {
        if (c < SLAB_CLASSES ? slab_class_ok(c, &bad) : firstfit_ok(&bad)) continue;
        heap_bad_free(HEAP_CORRUPT, (void *)bad, (uint64_t)__builtin_return_address(0));
        errors++;
    }
    return heapdebug_on ? errors + heapdebug_check() : errors;
}

static void *plain_alloc(size_t size, uint64_t caller) {
    if (!slab_on) return firstfit_alloc(size);           /* the old way, to compare */
    if (size <= SLAB_MAX_SIZE) return slab_alloc(size, caller);
    if (size <= PAGE_SIZE) return page_alloc_one();
    return pages_alloc(size);
}

static void plain_free(void *pointer, uint64_t caller) {
    if (is_vmalloc(pointer)) {
        pages_free(pointer, caller);
    } else if (is_slab_object(pointer) && ((uint64_t)pointer & (PAGE_SIZE - 1)) == 0) {
        page_free_one(pointer);
    } else if (is_slab_object(pointer)) {
        slab_free(pointer, caller);
    } else {
        firstfit_free(pointer, caller);
    }
}

void *heap_raw_alloc(size_t size, bool pages, size_t *room) {
    if (pages) *room = align_up(size);
    else if (slab_on && size <= SLAB_MAX_SIZE) *room = slab_room(size);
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

void slab_enable(bool on) {
    slab_on = on;       /* objects already handed out still go back where they came from */
}

bool slab_enabled(void) {
    return slab_on;
}
