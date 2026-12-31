#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The disk block cache: keeps recently used parts of the disks in memory,
   so reading the same sectors again does not go to the disk.

   It sits under blockdev_read and blockdev_write, so every file system uses it
   without knowing. It caches 4 KiB blocks (8 sectors, lined up on 8),
   and a read that misses fetches the whole block: the sectors after the
   ones asked for usually come next. When a disk is read in order, the
   next blocks are read ahead, several in one transfer (item 3), while the
   reader goes on (item 82).

   Writes are write-back by default: they change the cached block, and
   the disk gets them later, from the flusher thread (every 2 seconds),
   a sync, or when the block is evicted. The file systems mark themselves
   "not clean" on the disk before their first change (item 40), so a
   crash before the flush is noticed at the next boot. With write-back
   off, writes go to the disk at once (write-through). When the cache is
   full, the block used least recently makes room.

   Programs that map a file see the cached page itself, not a copy
   (item 83): bcache_map. */

#define BCACHE_BLOCK_SIZE    4096
#define BCACHE_BLOCK_SECTORS 8
#define BCACHE_CAPACITY      1024    /* blocks: 4 MiB at most, taken as needed */

struct bcache_stats {
    uint64_t pages;             /* it has: the blocks, and what forgotten ones left for new ones */
    uint64_t hits, misses, evictions;
    uint64_t writes;                 /* sectors written to the disk */
    uint64_t used, capacity;         /* blocks */
    uint64_t dirty;                  /* blocks changed, not yet on the disk */
    uint64_t written_back;           /* changed blocks written later */
    uint64_t read_ahead;             /* blocks read before they were asked for */
    uint64_t mapped;                 /* pages shared mappings show */
    bool enabled, write_back;
};

struct blockdev;

/* Called by blockdev_read and blockdev_write, for a whole disk; same
   meaning, through the cache. */
bool bcache_read(struct blockdev *disk, uint64_t lba, uint32_t count, void *buffer);
bool bcache_write(struct blockdev *disk, uint64_t lba, uint32_t count, const void *buffer);

/* Write the disk's changed blocks that are still only in the cache, in
   order. bcache_flush_all: every disk's. False if a write failed. */
bool bcache_flush(struct blockdev *disk);
bool bcache_flush_all(void);

/* Write-back (default) or write-through. Turning it off flushes first. */
bool bcache_set_write_back(bool on);

/* Start the thread that flushes changed blocks every 2 seconds. */
void bcache_start_flusher(void);

/* Mapping a cached block (item 83). `lba` is a multiple of
   BCACHE_BLOCK_SECTORS, on a whole disk. All of these but bcache_unmap may
   sleep. File systems use them for vfs_ops.map_page.

   bcache_map: the frame that holds the block, with one more reference for
   the caller (pmm_page_put lets go). Not shared: map it read-only and copy
   it on the first write (PTE_COW). When the block changes later, the cache
   takes a new page and this one stays as it was. Shared: the caller may
   write to it, and everyone sees that; the block stays cached until
   bcache_unmap. What is past its first `valid_bytes` is not part of the
   file, and zeroed. 0 if it cannot be: the disk failed, no memory, the cache
   is off, or (shared) too many are mapped. */
uint64_t bcache_map(struct blockdev *disk, uint64_t lba, bool shared, uint32_t valid_bytes);

/* A shared mapping wrote to the page: it goes to the disk with the next
   flush. What is past the first `valid_bytes` is not part of the file, and
   zeroed. False if the block is no longer that page's (its file let go of
   it): then nothing is written. */
bool bcache_mapped_written(struct blockdev *disk, uint64_t lba, uint64_t frame, uint32_t valid_bytes);

/* The shared mapping is over (its reference to the frame stays its own).
   Never sleeps: a program's memory may be freed by the reaper. */
void bcache_unmap(struct blockdev *disk, uint64_t lba, uint64_t frame);

/* A file gives these sectors back: mappings keep the pages they have, but
   what is written there next is no longer theirs. */
void bcache_unmap_blocks(struct blockdev *disk, uint64_t lba, uint32_t count);

/* The disk was pulled out, and no new calls for it come (blockdev_remove):
   forget all its blocks, also changed ones, once nobody uses them. */
void bcache_forget_disk(struct blockdev *disk);

/* Forget every cached block (their pages stay ready for reuse). */
void bcache_drop(void);

/* Turn the cache on or off. Off, every read goes to the disk. */
void bcache_enable(bool on);

void bcache_get_stats(struct bcache_stats *out);
