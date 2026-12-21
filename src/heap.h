#pragma once
#include <stddef.h>
#include <stdint.h>

void heap_init(void);

/* Allocate `size` bytes. Returns NULL if memory runs out. */
void *kmalloc(size_t size);

/* Give back memory from kmalloc. kfree(NULL) does nothing. */
void kfree(void *pointer);

/* How many bytes the heap has mapped now, and how many pages it has
   given back to the PMM (step 38). */
void heap_stats(uint64_t *mapped, uint64_t *returned);
