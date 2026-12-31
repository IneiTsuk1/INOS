#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

void heap_init(void);

/* Allocate `size` bytes. Returns NULL if memory runs out. Up to 1024
   bytes come from the slab caches, up to a page is a whole frame, and
   more is vmalloc (heap.c chooses). With the slabs off, all of it is the old
   first-fit heap. */
void *kmalloc(size_t size);

/* Give back memory from kmalloc. kfree(NULL) does nothing. */
void kfree(void *pointer);

/* Memory that is contiguous only in virtual addresses: whole pages mapped
   one by one, with an unmapped guard page after. kfree also frees it. */
void *vmalloc(size_t size);
void vfree(void *pointer);
/* Allocations and pages vmalloc holds now, and kmalloc's single pages. */
void vmalloc_stats(uint64_t *areas, uint64_t *pages, uint64_t *whole_pages);

/* How many bytes the heap has mapped now, and how many pages it has
   given back to the PMM (step 38). */
void heap_stats(uint64_t *mapped, uint64_t *returned);

/* How often the first-fit heap was asked for memory. It is not on kmalloc's
   way while the slab caches are on, so this stays 0. */
uint64_t heap_alloc_count(void);

/* Is every list of the allocators whole, and in debug mode (heapdebug.h) every
   canary? Returns how many are not; each is reported. */
uint64_t heap_check(void);

/* The slab caches for small sizes: switch them (for comparing), and list them. */
void slab_enable(bool on);
bool slab_enabled(void);
void slab_list(void);

/* Give every CPU's cached free objects back, so empty pages return to the PMM. */
void slab_flush(void);
