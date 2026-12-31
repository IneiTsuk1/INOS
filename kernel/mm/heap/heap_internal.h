#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "heapdebug.h"
#include "memory.h"

/* Shared by the files of the heap (this directory). Nothing else should
   include it. */

/* ---- heap.c: for the debug mode (heapdebug.c), the allocators with no records
   or canaries. */

/* At least `size` bytes, and in *room how many there are. `pages`: from
   vmalloc, with an unmapped page before and after. */
void *heap_raw_alloc(size_t size, bool pages, size_t *room);
void heap_raw_free(void *pointer, uint64_t caller);

/* For heaptest.c: write over the link in a free slab object, as a program
   error would. False if it is on no free list now. The caller holds another
   object of the same page, so that the page stays a slab page. */
bool slab_damage_link(void *object);

/* The biggest size the slab caches serve. */
#define SLAB_MAX_SIZE 1024

/* A random number from boot: canaries and free lists are mixed with it, so
   that an overrun cannot write what belongs there. */
extern uint64_t heap_secret;

/* kfree got something it must not free: say so, and leave it alone. With no
   heap lock held. */
void heap_bad_free(enum heap_error_kind kind, const void *pointer, uint64_t caller);

/* ---- slab.c: up to SLAB_MAX_SIZE bytes. */

#define SLAB_CLASSES 7          /* 16, 32, 64, 128, 256, 512, 1024 */

void *slab_alloc(size_t size, uint64_t caller);
void slab_free(void *pointer, uint64_t caller);
size_t slab_room(size_t size);          /* what an object for `size` bytes really holds */
/* Is class c's list of pages, and each page's list of objects, whole? If not,
   *bad is where it is not. */
bool slab_class_ok(int c, uint64_t *bad);

/* In the HHDM: a slab object, or a whole page if it is page aligned. */
static inline bool is_slab_object(const void *pointer) {
    return (uint64_t)pointer >= hhdm_offset && (uint64_t)pointer < KERNEL_HEAP_START;
}

/* ---- vmalloc.c: whole pages. */

#define VMALLOC_PAGES ((VMALLOC_END - VMALLOC_START) / PAGE_SIZE)    /* 1 GiB of addresses */

void *page_alloc_one(void);             /* one page, through the HHDM */
void page_free_one(void *pointer);
void *pages_alloc(size_t size);         /* mapped one by one, with a guard page after */
void pages_free(void *pointer, uint64_t caller);

static inline bool is_vmalloc(const void *pointer) {
    uint64_t a = (uint64_t)pointer;
    return a >= VMALLOC_START && a < VMALLOC_START + VMALLOC_PAGES * PAGE_SIZE;
}

/* ---- firstfit.c: everything, while the slab caches are off. */

void firstfit_init(void);
void *firstfit_alloc(size_t size);
void firstfit_free(void *pointer, uint64_t caller);
bool firstfit_ok(uint64_t *bad);        /* do its blocks follow each other to the end? */
