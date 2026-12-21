#include "bcache.h"
#include "blockdev.h"
#include "memory.h"
#include "mutex.h"
#include "pmm.h"
#include "string.h"
#include "heap.h"
#include "print.h"
#include "thread.h"
#include "vfs.h"

#define HASH_SIZE 2048                  /* a power of two, twice the capacity */

struct entry {
    int drive;                          /* the whole disk's blockdev index */
    uint64_t block;                     /* sector / BCACHE_BLOCK_SECTORS */
    uint8_t *data;                      /* one page, from pmm_alloc_page */
    uint8_t dirty;                      /* write-back: sectors (bit n: sector n)
                                           changed here but not yet on the disk */
    struct entry *hash_next;            /* the next entry in its hash chain */
    struct entry *newer, *older;        /* the LRU list, or the free list (older) */
};

static struct entry entries[BCACHE_CAPACITY];
static struct entry *hash[HASH_SIZE];
static struct entry *newest, *oldest;  /* every cached block, newest used first */
static struct entry *free_list;        /* entries that held a block and were let go */
static uint64_t never_used = 0;         /* entries[never_used..] have never held one */
static uint64_t used;                   /* entries holding a block now */
static bool enabled = true;
static bool write_back = true;          /* false: every write goes to the disk at once */
static uint64_t dirty_blocks;
static struct bcache_stats stats;

/* Read-ahead: per disk, the block after the last miss. A miss there
   means the disk is being read in order, so read more blocks at once,
   twice as many each time, up to READ_AHEAD_MAX. */
#define READ_AHEAD_MAX 16
#define MAX_DISKS 16
static uint64_t next_expected[MAX_DISKS];
static uint32_t ahead[MAX_DISKS];

/* One lock for everything: a miss holds it while the disk reads, but the
   disk can only do one thing at a time anyway. */
static struct mutex cache_lock;
MUTEX_STATS(bcache, &cache_lock, "block cache");

static struct entry **chain(int drive, uint64_t block) {
    uint32_t h = ((uint32_t)block * 2654435761u) ^ (uint32_t)(block >> 32) ^ (uint32_t)drive;   /* Knuth's multiplier */
    return &hash[h & (HASH_SIZE - 1)];
}

static struct entry *lookup(int drive, uint64_t block) {
    for (struct entry *e = *chain(drive, block); e; e = e->hash_next) {
        if (e->block == block && e->drive == drive) return e;
    }
    return NULL;
}

/* ---- The LRU list ------------------------------------------------------- */

static void unlink_lru(struct entry *e) {
    if (e->newer) e->newer->older = e->older;
    else newest = e->older;
    if (e->older) e->older->newer = e->newer;
    else oldest = e->newer;
}

static void push_newest(struct entry *e) {
    e->newer = NULL;
    e->older = newest;
    if (newest) newest->newer = e;
    else oldest = e;
    newest = e;
}

/* Take `e` out of the hash table and the LRU list. */
static void forget(struct entry *e) {
    struct entry **link = chain(e->drive, e->block);
    while (*link != e) link = &(*link)->hash_next;
    *link = e->hash_next;
    unlink_lru(e);
    used--;
}

/* Write a block's changed sectors to the disk (each run of them as one
   transfer). False if the disk refused: the change is lost then, and the
   disk layer has said so. */
static bool write_out(struct entry *e) {
    struct blockdev *disk = blockdev_get(e->drive);
    bool ok = disk != NULL;
    uint64_t first = e->block * BCACHE_BLOCK_SECTORS;
    for (int s = 0; ok && s < BCACHE_BLOCK_SECTORS; ) {
        if (!(e->dirty & (1u << s))) {
            s++;
            continue;
        }
        int run = s;
        while (run < BCACHE_BLOCK_SECTORS && (e->dirty & (1u << run))) run++;
        ok = blockdev_transfer(disk, true, first + s, run - s, e->data + s * SECTOR_SIZE);
        stats.writes += run - s;
        s = run;
    }
    if (e->dirty) {
        e->dirty = 0;
        dirty_blocks--;
        stats.written_back++;
    }
    return ok;
}

/* An entry with a page to fill: a free one, a new one, or the oldest
   block's (written to the disk first if it changed). NULL if out of
   memory and nothing to evict. */
static struct entry *take_entry(void) {
    struct entry *e = free_list;
    if (e) {
        free_list = e->older;
        return e;
    }
    if (never_used < BCACHE_CAPACITY) {
        uint64_t page = pmm_alloc_page();
        if (page) {
            e = &entries[never_used++];
            e->data = phys_to_virt(page);
            return e;
        }
    }
    if (oldest == NULL) return NULL;
    e = oldest;
    if (e->dirty) write_out(e);
    forget(e);
    stats.evictions++;
    return e;
}

static void give_back(struct entry *e) {
    e->older = free_list;
    free_list = e;
}

static void insert(struct entry *e, int drive, uint64_t block) {
    e->drive = drive;
    e->block = block;
    e->dirty = 0;
    struct entry **head = chain(drive, block);
    e->hash_next = *head;
    *head = e;
    push_newest(e);
    used++;
}

/* ---- Reading and writing ------------------------------------------------ */

/* After a miss on `block`: if the one before missed too, the disk is
   being read in order, so fetch the next blocks now, in one transfer,
   rather than one miss at a time. Blocks already cached stop it. */
static void read_ahead(struct blockdev *disk, uint64_t block) {
    int d = disk->index;
    if (d < 0 || d >= MAX_DISKS) return;
    bool in_order = block == next_expected[d];
    next_expected[d] = block + 1;
    if (!in_order) {
        ahead[d] = 0;
        return;
    }
    ahead[d] = ahead[d] ? ahead[d] * 2 : 2;
    if (ahead[d] > READ_AHEAD_MAX) ahead[d] = READ_AHEAD_MAX;
    uint32_t count = 0;
    uint64_t total_blocks = disk->sectors / BCACHE_BLOCK_SECTORS;
    while (count < ahead[d] && block + 1 + count < total_blocks &&
           lookup(d, block + 1 + count) == NULL) count++;
    if (count == 0) return;
    uint8_t *buffer = kmalloc((size_t)count * BCACHE_BLOCK_SIZE);
    if (buffer == NULL) return;
    if (blockdev_transfer(disk, false, (block + 1) * BCACHE_BLOCK_SECTORS,
                          count * BCACHE_BLOCK_SECTORS, buffer)) {
        for (uint32_t i = 0; i < count; i++) {
            struct entry *e = take_entry();
            if (e == NULL) break;
            memcpy(e->data, buffer + (size_t)i * BCACHE_BLOCK_SIZE, BCACHE_BLOCK_SIZE);
            insert(e, d, block + 1 + i);
            stats.read_ahead++;
        }
        next_expected[d] = block + 1 + count;
    }
    kfree(buffer);
}

bool bcache_read(struct blockdev *disk, uint64_t lba, uint32_t count, void *buffer) {
    if (!enabled) return blockdev_transfer(disk, false, lba, count, buffer);
    int drive = disk->index;
    uint8_t *out = buffer;
    uint64_t end = (uint64_t)lba + count;
    bool ok = true;
    mutex_lock(&cache_lock);
    for (uint64_t sector = lba; ok && sector < end; ) {
        uint64_t block = sector / BCACHE_BLOCK_SECTORS;
        uint32_t offset = (uint32_t)(sector % BCACHE_BLOCK_SECTORS);
        uint32_t n = BCACHE_BLOCK_SECTORS - offset;
        if (n > end - sector) n = (uint32_t)(end - sector);

        struct entry *e = lookup(drive, block);
        if (e) {
            stats.hits++;
            unlink_lru(e);
            push_newest(e);
        } else {
            uint64_t first = (uint64_t)block * BCACHE_BLOCK_SECTORS;
            bool whole_block_on_disk = first + BCACHE_BLOCK_SECTORS <= disk->sectors;
            e = whole_block_on_disk ? take_entry() : NULL;
            if (e == NULL) {
                /* The disk's last, partial block, or no memory: read past the cache. */
                ok = blockdev_transfer(disk, false, sector, n, out);
                out += n * SECTOR_SIZE;
                sector += n;
                continue;
            }
            stats.misses++;
            if (!blockdev_transfer(disk, false, first, BCACHE_BLOCK_SECTORS, e->data)) {
                give_back(e);
                ok = false;
                break;
            }
            insert(e, drive, block);
            read_ahead(disk, block);
        }
        memcpy(out, e->data + offset * SECTOR_SIZE, n * SECTOR_SIZE);
        out += n * SECTOR_SIZE;
        sector += n;
    }
    mutex_unlock(&cache_lock);
    return ok;
}

/* Write-through: to the disk now, and keep cached copies up to date. */
static bool write_through(struct blockdev *disk, uint64_t lba, uint32_t count, const void *buffer) {
    int drive = disk->index;
    bool ok = blockdev_transfer(disk, true, lba, count, (void *)buffer);
    stats.writes += count;
    /* Bring every cached block the write touched up to date. If the write
       failed, nobody knows what the disk holds now: forget those blocks. */
    const uint8_t *in = buffer;
    uint64_t end = (uint64_t)lba + count;
    for (uint64_t sector = lba; sector < end; ) {
        uint64_t block = sector / BCACHE_BLOCK_SECTORS;
        uint32_t offset = (uint32_t)(sector % BCACHE_BLOCK_SECTORS);
        uint32_t n = BCACHE_BLOCK_SECTORS - offset;
        if (n > end - sector) n = (uint32_t)(end - sector);
        struct entry *e = lookup(drive, block);
        if (e && ok) {
            memcpy(e->data + offset * SECTOR_SIZE, in, n * SECTOR_SIZE);
        } else if (e) {
            if (e->dirty) {
                e->dirty = 0;
                dirty_blocks--;
            }
            forget(e);
            give_back(e);
        }
        in += n * SECTOR_SIZE;
        sector += n;
    }
    return ok;
}

/* Write-back (item 3): change the cached block and mark the sectors
   dirty; bcache_flush (or eviction) puts them on the disk later. A
   write to part of a block that is not cached reads the block first. */
static bool write_back_into(struct blockdev *disk, uint64_t lba, uint32_t count, const void *buffer) {
    int drive = disk->index;
    const uint8_t *in = buffer;
    uint64_t end = (uint64_t)lba + count;
    for (uint64_t sector = lba; sector < end; ) {
        uint64_t block = sector / BCACHE_BLOCK_SECTORS;
        uint32_t offset = (uint32_t)(sector % BCACHE_BLOCK_SECTORS);
        uint32_t n = BCACHE_BLOCK_SECTORS - offset;
        if (n > end - sector) n = (uint32_t)(end - sector);
        struct entry *e = lookup(drive, block);
        uint64_t first = block * BCACHE_BLOCK_SECTORS;
        if (e == NULL && first + BCACHE_BLOCK_SECTORS <= disk->sectors && (e = take_entry()) != NULL) {
            if (n < BCACHE_BLOCK_SECTORS &&
                !blockdev_transfer(disk, false, first, BCACHE_BLOCK_SECTORS, e->data)) {
                give_back(e);
                return false;
            }
            insert(e, drive, block);
        }
        if (e == NULL) {
            /* The disk's last, partial block, or no memory: write it now. */
            if (!write_through(disk, sector, n, in)) return false;
        } else {
            memcpy(e->data + offset * SECTOR_SIZE, in, n * SECTOR_SIZE);
            if (e->dirty == 0) dirty_blocks++;
            e->dirty |= (uint8_t)(((1u << n) - 1) << offset);
            unlink_lru(e);
            push_newest(e);
        }
        in += n * SECTOR_SIZE;
        sector += n;
    }
    return true;
}

bool bcache_write(struct blockdev *disk, uint64_t lba, uint32_t count, const void *buffer) {
    mutex_lock(&cache_lock);
    bool ok = enabled && write_back ? write_back_into(disk, lba, count, buffer)
                                    : write_through(disk, lba, count, buffer);
    mutex_unlock(&cache_lock);
    return ok;
}

/* Sort entries by disk and block, so a flush writes in order. */
static void sort_entries(struct entry **list, uint64_t n) {
    for (uint64_t gap = n / 2; gap > 0; gap /= 2) {           /* Shell sort */
        for (uint64_t i = gap; i < n; i++) {
            struct entry *e = list[i];
            uint64_t j = i;
            while (j >= gap && (list[j - gap]->drive > e->drive ||
                   (list[j - gap]->drive == e->drive && list[j - gap]->block > e->block))) {
                list[j] = list[j - gap];
                j -= gap;
            }
            list[j] = e;
        }
    }
}

/* Write the changed blocks of `disk` (NULL: of every disk). */
static bool flush(struct blockdev *disk) {
    mutex_lock(&cache_lock);
    bool ok = true;
    if (dirty_blocks > 0) {
        struct entry **list = kmalloc(dirty_blocks * sizeof(*list));
        uint64_t n = 0;
        for (uint64_t i = 0; i < never_used; i++) {
            struct entry *e = &entries[i];
            if (!e->dirty || (disk && e->drive != disk->index)) continue;
            if (list) list[n++] = e;
            else ok = write_out(e) && ok;               /* no memory: in any order */
        }
        if (list) {
            sort_entries(list, n);
            for (uint64_t i = 0; i < n; i++) ok = write_out(list[i]) && ok;
            kfree(list);
        }
    }
    mutex_unlock(&cache_lock);
    return ok;
}

bool bcache_flush(struct blockdev *disk) {
    return flush(disk);
}

bool bcache_flush_all(void) {
    return flush(NULL);
}

bool bcache_set_write_back(bool on) {
    bool ok = true;
    if (!on) ok = bcache_flush_all();
    mutex_lock(&cache_lock);
    write_back = on;
    mutex_unlock(&cache_lock);
    return ok;
}

/* The flusher thread: changed blocks reach the disk within about
   FLUSH_SECONDS, and the file systems are marked clean again (vfs_sync),
   so a crash loses at most that much. */
#define FLUSH_SECONDS 2

static void flusher(void *arg) {
    (void)arg;
    for (;;) {
        thread_sleep(FLUSH_SECONDS * 1000);
        /* Even with nothing waiting here (write-through), a file system
           that changed is marked "not clean" until a sync: do one. A
           file system with no changes returns at once. */
        vfs_sync();
        bcache_flush_all();
    }
}

void bcache_start_flusher(void) {
    thread_create("bflush", flusher, NULL);
}

/* ---- Control ------------------------------------------------------------ */

void bcache_drop(void) {
    bcache_flush_all();                 /* changes are not dropped */
    mutex_lock(&cache_lock);
    while (oldest) {
        if (oldest->dirty) write_out(oldest);
        struct entry *e = oldest;
        forget(e);
        give_back(e);
    }
    mutex_unlock(&cache_lock);
}

void bcache_enable(bool on) {
    if (!on) bcache_flush_all();
    mutex_lock(&cache_lock);
    enabled = on;
    mutex_unlock(&cache_lock);
    /* Writes still update cached blocks while it is off, but drop them
       anyway so turning it back on starts from a known state. */
    if (!on) bcache_drop();
}

void bcache_get_stats(struct bcache_stats *out) {
    mutex_lock(&cache_lock);
    *out = stats;
    out->used = used;
    out->capacity = BCACHE_CAPACITY;
    out->enabled = enabled;
    out->write_back = write_back;
    out->dirty = dirty_blocks;
    mutex_unlock(&cache_lock);
}
