#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "limine.h"

/* The biggest block: 2^MAX_ORDER pages (4 MiB). */
#define MAX_ORDER 10

void pmm_init(struct limine_memmap_response *memmap);

/* Three ways to get physical memory, from the most common to the most
   general. Each returns a physical address (0 when there is no memory);
   the contents are whatever was there before. Free with the matching
   call and the same size.

   pmm_alloc_page: one 4 KiB frame, through this CPU's page cache, so most
   calls take no shared lock. Page tables, the heap, user pages.

   pmm_alloc_pages: 2^order contiguous frames aligned to their size (order
   2 is 16 KiB on a 16 KiB boundary), straight from the buddy lists.

   pmm_alloc_contiguous: `count` contiguous frames, any count, starting on
   an `alignment`-byte boundary (a power of two, at least PAGE_SIZE; 0
   means PAGE_SIZE). Up to 2^MAX_ORDER pages it takes one buddy block and
   gives the unused tail back at once; bigger runs are carved out of the
   lists by a slower search. For DMA rings and driver buffers. */
uint64_t pmm_alloc_page(void);
void pmm_free_page(uint64_t phys);

uint64_t pmm_alloc_pages(int order);
void pmm_free_pages(uint64_t phys, int order);

uint64_t pmm_alloc_contiguous(uint64_t count, uint64_t alignment);
void pmm_free_contiguous(uint64_t phys, uint64_t count);

uint64_t pmm_free_frames(void);

/* Pages that more than one address space maps (fork's copy-on-write).
   A frame from pmm_alloc_page has one owner. pmm_page_share adds one more;
   pmm_page_put lets go of one, and frees the frame when it was the last;
   pmm_page_shared tells whether anyone else has it. */
void pmm_page_share(uint64_t phys);
void pmm_page_put(uint64_t phys);
bool pmm_page_shared(uint64_t phys);

struct pmm_stats {
    uint64_t blocks[MAX_ORDER + 1];     /* free blocks of each order    */
    uint64_t cached;                    /* free pages in the CPU caches */
    uint64_t free_frames, total_frames, reserved_frames;
    uint64_t metadata_bytes;            /* the bitmap and state bytes   */
};
void pmm_get_stats(struct pmm_stats *out);
