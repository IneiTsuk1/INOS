#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "limine.h"

/* The biggest block: 2^MAX_ORDER pages (4 MiB). */
#define MAX_ORDER 10

/* What a frame is used for. Every allocated frame has one owner, a kind of
   use rather than a program: it says who may touch the page and what for.
   From PAGE_USER on, a program may have the page in its address space;
   vmm_map_user refuses all others. */
enum page_owner {
    PAGE_FREE,
    PAGE_RESERVED,          /* the kernel itself, firmware, devices: never handed out */
    PAGE_KERNEL,            /* drivers' buffers and the rest: what pmm_alloc_page gives */
    PAGE_TABLE,             /* page tables                                     */
    PAGE_HEAP,              /* kmalloc and vmalloc                             */
    PAGE_STACK,             /* kernel stacks                                   */
    PAGE_DMA,               /* devices read and write it on their own          */
    PAGE_MODULE,            /* kernel modules' code and constants: read-only   */
    PAGE_USER,              /* a program's own: code, data, heap, stack        */
    PAGE_FILE,              /* the block cache, and files programs have mapped */
    PAGE_SHARED,            /* shared memory (shm_open), and the time page     */
    PAGE_GRAPHICS,          /* the picture that goes on the screen             */
    PAGE_OWNERS
};

/* The owner's name, one word: "tables", "programs" ... */
const char *pmm_owner_name(enum page_owner owner);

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
uint64_t pmm_alloc_page_for(enum page_owner owner);     /* the same, for a given use */
void pmm_free_page(uint64_t phys);

uint64_t pmm_alloc_pages(int order);
void pmm_free_pages(uint64_t phys, int order);

uint64_t pmm_alloc_contiguous(uint64_t count, uint64_t alignment);
void pmm_free_contiguous(uint64_t phys, uint64_t count);

/* Say what `count` allocated frames from `phys` on are for. Freeing a frame
   ends it. */
void pmm_set_owner(uint64_t phys, uint64_t count, enum page_owner owner);

/* What a frame is for now. PAGE_RESERVED for anything that is not RAM of ours. */
enum page_owner pmm_owner(uint64_t phys);

/* Memory that the boot loader had something in, from `start` up to `end`, both on
   a page: from now on it is free memory like any other. Returns how many frames
   that gave. What lies above the end of ordinary memory has no place in the
   tables, and stays reserved. */
uint64_t pmm_release_reserved(uint64_t start, uint64_t end);

uint64_t pmm_free_frames(void);

/* Pages that more than one address space maps (fork's copy-on-write).
   A frame from pmm_alloc_page has one owner. pmm_page_share adds one more;
   pmm_page_put lets go of one, and frees the frame when it was the last;
   pmm_page_shared tells whether anyone else has it. pmm_free_page refuses a
   frame that is still shared. */
void pmm_page_share(uint64_t phys);
void pmm_page_put(uint64_t phys);
bool pmm_page_shared(uint64_t phys);

struct pmm_stats {
    uint64_t blocks[MAX_ORDER + 1];     /* free blocks of each order    */
    uint64_t cached;                    /* free pages in the CPU caches */
    uint64_t free_frames, total_frames, reserved_frames;
    uint64_t metadata_bytes;            /* the bitmap and state bytes   */
    uint64_t owned[PAGE_OWNERS];        /* frames by owner; free and reserved ones too */
};
void pmm_get_stats(struct pmm_stats *out);

/* Count the frames of each owner one by one, to compare with pmm_get_stats. */
void pmm_count_owners(uint64_t owned[PAGE_OWNERS]);
