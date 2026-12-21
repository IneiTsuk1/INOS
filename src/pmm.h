#pragma once
#include <stdint.h>
#include "limine.h"

void pmm_init(struct limine_memmap_response *memmap);

/* Returns the physical address of a free 4 KiB frame, or 0 if memory is full. */
uint64_t pmm_alloc(void);

/* Gives a frame back. */
void pmm_free(uint64_t phys);

uint64_t pmm_free_frames(void);
