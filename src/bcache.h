#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The disk block cache: keeps recently used parts of the disks in memory,
   so reading the same sectors again does not go to the disk.

   It sits under blockdev_read and blockdev_write, so every file system uses it
   without knowing. It caches 4 KiB blocks (8 sectors, lined up on 8),
   and a read that misses fetches the whole block: the sectors after the
   ones asked for usually come next. Misses in a row read ahead several
   blocks in one transfer (item 3).

   Writes are write-back by default: they change the cached block, and
   the disk gets them later, from the flusher thread (every 2 seconds),
   a sync, or when the block is evicted. The file systems mark themselves
   "not clean" on the disk before their first change (item 40), so a
   crash before the flush is noticed at the next boot. With write-back
   off, writes go to the disk at once (write-through). When the cache is
   full, the block used least recently makes room. */

#define BCACHE_BLOCK_SIZE    4096
#define BCACHE_BLOCK_SECTORS 8
#define BCACHE_CAPACITY      1024    /* blocks: 4 MiB at most, taken as needed */

struct bcache_stats {
    uint64_t hits, misses, evictions;
    uint64_t writes;                 /* sectors written to the disk */
    uint64_t used, capacity;         /* blocks */
    uint64_t dirty;                  /* blocks changed, not yet on the disk */
    uint64_t written_back;           /* changed blocks written later */
    uint64_t read_ahead;             /* blocks read before they were asked for */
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

/* Forget every cached block (their pages stay ready for reuse). */
void bcache_drop(void);

/* Turn the cache on or off. Off, every read goes to the disk. */
void bcache_enable(bool on);

void bcache_get_stats(struct bcache_stats *out);
