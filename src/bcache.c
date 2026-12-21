#include "bcache.h"
#include "ata.h"
#include "memory.h"
#include "mutex.h"
#include "pmm.h"
#include "string.h"

#define HASH_SIZE 2048                  /* a power of two, twice the capacity */

struct entry {
    int drive;
    uint32_t block;                     /* sector / BCACHE_BLOCK_SECTORS */
    uint8_t *data;                      /* one page, from pmm_alloc_page */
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
static struct bcache_stats stats;

/* One lock for everything: a miss holds it while the disk reads, but the
   disk can only do one thing at a time anyway. */
static struct mutex cache_lock;
MUTEX_STATS(bcache, &cache_lock, "block cache");

static struct entry **chain(int drive, uint32_t block) {
    uint32_t h = (block * 2654435761u) ^ (uint32_t)drive;   /* Knuth's multiplier */
    return &hash[h & (HASH_SIZE - 1)];
}

static struct entry *lookup(int drive, uint32_t block) {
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

/* An entry with a page to fill: a free one, a new one, or the oldest
   block's. NULL if out of memory and nothing to evict. */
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
    forget(e);
    stats.evictions++;
    return e;
}

static void give_back(struct entry *e) {
    e->older = free_list;
    free_list = e;
}

static void insert(struct entry *e, int drive, uint32_t block) {
    e->drive = drive;
    e->block = block;
    struct entry **head = chain(drive, block);
    e->hash_next = *head;
    *head = e;
    push_newest(e);
    used++;
}

/* ---- Reading and writing ------------------------------------------------ */

bool bcache_read(int drive, uint32_t lba, uint8_t count, void *buffer) {
    if (!enabled) return ata_read_disk(drive, lba, count, buffer);
    uint8_t *out = buffer;
    uint64_t end = (uint64_t)lba + count;
    bool ok = true;
    mutex_lock(&cache_lock);
    for (uint64_t sector = lba; ok && sector < end; ) {
        uint32_t block = (uint32_t)(sector / BCACHE_BLOCK_SECTORS);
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
            bool whole_block_on_disk = first + BCACHE_BLOCK_SECTORS <= ata_sector_count(drive);
            e = whole_block_on_disk ? take_entry() : NULL;
            if (e == NULL) {
                /* The disk's last, partial block, or no memory: read past the cache. */
                ok = ata_read_disk(drive, (uint32_t)sector, (uint8_t)n, out);
                out += n * SECTOR_SIZE;
                sector += n;
                continue;
            }
            stats.misses++;
            if (!ata_read_disk(drive, (uint32_t)first, BCACHE_BLOCK_SECTORS, e->data)) {
                give_back(e);
                ok = false;
                break;
            }
            insert(e, drive, block);
        }
        memcpy(out, e->data + offset * SECTOR_SIZE, n * SECTOR_SIZE);
        out += n * SECTOR_SIZE;
        sector += n;
    }
    mutex_unlock(&cache_lock);
    return ok;
}

bool bcache_write(int drive, uint32_t lba, uint8_t count, const void *buffer) {
    mutex_lock(&cache_lock);
    bool ok = ata_write_disk(drive, lba, count, buffer);
    stats.writes += count;
    /* Bring every cached block the write touched up to date. If the write
       failed, nobody knows what the disk holds now: forget those blocks. */
    const uint8_t *in = buffer;
    uint64_t end = (uint64_t)lba + count;
    for (uint64_t sector = lba; sector < end; ) {
        uint32_t block = (uint32_t)(sector / BCACHE_BLOCK_SECTORS);
        uint32_t offset = (uint32_t)(sector % BCACHE_BLOCK_SECTORS);
        uint32_t n = BCACHE_BLOCK_SECTORS - offset;
        if (n > end - sector) n = (uint32_t)(end - sector);
        struct entry *e = lookup(drive, block);
        if (e && ok) {
            memcpy(e->data + offset * SECTOR_SIZE, in, n * SECTOR_SIZE);
        } else if (e) {
            forget(e);
            give_back(e);
        }
        in += n * SECTOR_SIZE;
        sector += n;
    }
    mutex_unlock(&cache_lock);
    return ok;
}

/* ---- Control ------------------------------------------------------------ */

void bcache_drop(void) {
    mutex_lock(&cache_lock);
    while (oldest) {
        struct entry *e = oldest;
        forget(e);
        give_back(e);
    }
    mutex_unlock(&cache_lock);
}

void bcache_enable(bool on) {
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
    mutex_unlock(&cache_lock);
}
