#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* What heap.c lets the debug mode (heapdebug.c) use: the allocators
   themselves, with no records or canaries. Nothing else should. */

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
