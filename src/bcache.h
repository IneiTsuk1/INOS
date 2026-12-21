#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The disk block cache: keeps recently used parts of the disks in memory,
   so reading the same sectors again does not go to the disk.

   It sits under ata_read and ata_write, so every file system uses it
   without knowing. It caches 4 KiB blocks (8 sectors, lined up on 8),
   and a read that misses fetches the whole block: the sectors after the
   ones asked for usually come next. Writes go to the disk at once
   (write-through), and the cached copy is updated too, so nothing is lost
   if the machine stops. When it is full, the block used least recently
   makes room. */

#define BCACHE_BLOCK_SIZE    4096
#define BCACHE_BLOCK_SECTORS 8
#define BCACHE_CAPACITY      1024    /* blocks: 4 MiB at most, taken as needed */

struct bcache_stats {
    uint64_t hits, misses, evictions;
    uint64_t writes;                 /* sectors written through to the disk */
    uint64_t used, capacity;         /* blocks */
    bool enabled;
};

/* Called by ata_read and ata_write; same meaning, through the cache. */
bool bcache_read(int drive, uint32_t lba, uint8_t count, void *buffer);
bool bcache_write(int drive, uint32_t lba, uint8_t count, const void *buffer);

/* Forget every cached block (their pages stay ready for reuse). */
void bcache_drop(void);

/* Turn the cache on or off. Off, every read goes to the disk. */
void bcache_enable(bool on);

void bcache_get_stats(struct bcache_stats *out);
