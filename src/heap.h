#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

void heap_init(void);

/* Allocate `size` bytes. Returns NULL if memory runs out. Up to 1024
   bytes come from the slab caches (heap.c), the rest from the heap. */
void *kmalloc(size_t size);

/* Give back memory from kmalloc. kfree(NULL) does nothing. */
void kfree(void *pointer);

/* How many bytes the heap has mapped now, and how many pages it has
   given back to the PMM (step 38). */
void heap_stats(uint64_t *mapped, uint64_t *returned);

/* The slab caches for small sizes: switch them (for comparing), and list them. */
void slab_enable(bool on);
bool slab_enabled(void);
void slab_list(void);

/* Give every CPU's cached free objects back, so empty pages return to the PMM. */
void slab_flush(void);
