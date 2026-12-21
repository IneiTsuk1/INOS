#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "limine.h"

/* The biggest block: 2^MAX_ORDER pages (4 MiB). */
#define MAX_ORDER 10

void pmm_init(struct limine_memmap_response *memmap);

/* Returns the physical address of a free 4 KiB frame, or 0 if memory is
   full. Its contents are whatever was there before. */
uint64_t pmm_alloc(void);

/* Gives a frame from pmm_alloc back. */
void pmm_free(uint64_t phys);

/* 2^order contiguous frames, aligned to their size (order 2: 16 KiB on a
   16 KiB boundary), for DMA buffers and other physically contiguous needs.
   Returns the first frame's address, or 0. */
uint64_t pmm_alloc_pages(int order);

/* Gives back a block from pmm_alloc_pages, with the same order. */
void pmm_free_pages(uint64_t phys, int order);

uint64_t pmm_free_frames(void);

/* Pages that more than one address space maps (fork's copy-on-write).
   A frame from pmm_alloc has one owner. pmm_page_share adds one more;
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
