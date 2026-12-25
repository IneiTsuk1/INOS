#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Swap: private pages of programs written to a swap file when RAM runs
   low, and read back when touched (mmap.c decides which pages; this file
   keeps the slots and does the I/O).

   A page that is out is a page table entry that is not present, with
   PTE_SWAP set and its slot number where the frame address would be.
   A slot can be in more than one address space after fork: it counts
   its users, and is free again when the last one lets go. */

/* Start swapping to the file at `path`, made (or grown) to `mib` MiB.
   0, or -errno: EBUSY if swap is already on. */
int swap_enable(const char *path, uint64_t mib);
bool swap_enabled(void);

/* Is there a free slot (as far as one can tell without the lock)? Without one,
   it is no use to look for pages to write. */
bool swap_has_room(void);

/* Write a page to a new slot: its entry (slot | PTE_SWAP), or 0 if the
   swap file is full or the write failed. May sleep. */
uint64_t swap_write(const void *page);

/* Read slot `entry` into `page`. False on a read error. May sleep. */
bool swap_read(uint64_t entry, void *page);

/* One more / one less user of a slot (fork; unmap, exit, swap-in).
   Never sleep. */
void swap_slot_dup(uint64_t entry);
void swap_slot_put(uint64_t entry);

struct swap_stats {
    uint64_t slots, used;       /* the file's size and how much of it is in use, in pages */
    uint64_t outs, ins;         /* pages written out and read back so far */
    uint64_t failed;            /* writes that failed (file full, or an I/O error) */
};
void swap_get_stats(struct swap_stats *out);
const char *swap_path(void);
