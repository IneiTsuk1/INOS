#include "bcache.h"
#include "blockdev.h"
#include "lock.h"
#include "memory.h"
#include "mutex.h"
#include "pmm.h"
#include "string.h"
#include "print.h"
#include "thread.h"
#include "tsc.h"
#include "vfs.h"

/* The cache is split into shards (item 84), each with its own lock, hash
   table, entries and LRU list, so work on different blocks, and on
   different disks, does not meet. RUN blocks in a row share a shard: a
   file read in order goes round all of them.

   A shard's lock is a spinlock, held only to look things up: never while
   the disk works. What protects a block's contents instead is its `busy`
   flag: whoever sets it has the block to itself, to copy from or to it or
   while the disk reads or writes it, and others sleep until it is clear. An
   interrupt may clear it, which a mutex would not allow: that is how reads
   ahead finish with nobody waiting for them (item 82).

   A thread that waits for a busy block holds no other one, except the
   flusher. Who holds a block never waits for the flusher: only for the
   disk, for which it may need a request, so the flusher never keeps more
   than half of a disk's requests (flush_limit). So no deadlock. */
#define SHARDS         8
#define RUN            16
#define SHARD_ENTRIES  (BCACHE_CAPACITY / SHARDS)
#define SHARD_HASH     256              /* a power of two, twice the entries */
#define MAPPED_MAX     (SHARD_ENTRIES / 2)

struct entry {
    int drive;                          /* the whole disk's blockdev index */
    uint64_t block;                     /* sector / BCACHE_BLOCK_SECTORS */
    uint8_t *data;                      /* one page, or NULL while it is free */
    bool cached;                        /* in the hash table */
    bool valid;                         /* holds what the disk does, or newer */
    bool dirty;                         /* newer: the disk does not have it yet */
    bool busy;                          /* somebody has it to themselves */
    bool ahead_mark;                    /* read ahead: once this is wanted, read more */
    int pins;                           /* threads that want or have it: it must stay */
    int mapped;                         /* shared mappings that show this very page */
    struct entry *hash_next;            /* the next entry in its hash chain */
    struct entry *newer, *older;        /* the LRU list, or the free list (older) */
};

struct shard {
    struct lock lock;
    struct entry *hash[SHARD_HASH];
    struct entry *newest, *oldest;      /* every cached block, newest used first */
    struct entry *free_list;            /* entries that held a block and were let go */
    struct entry entries[SHARD_ENTRIES];
    int never_used;                     /* entries[never_used..] have never held one */
    struct wait_queue waiters;          /* for any busy block in the shard */
    uint64_t used, dirty, mapped;
    struct bcache_stats stats;
};
static struct shard shards[SHARDS];

LOCK_STATS(bcache0, &shards[0].lock, "block cache 0");
LOCK_STATS(bcache1, &shards[1].lock, "block cache 1");
LOCK_STATS(bcache2, &shards[2].lock, "block cache 2");
LOCK_STATS(bcache3, &shards[3].lock, "block cache 3");
LOCK_STATS(bcache4, &shards[4].lock, "block cache 4");
LOCK_STATS(bcache5, &shards[5].lock, "block cache 5");
LOCK_STATS(bcache6, &shards[6].lock, "block cache 6");
LOCK_STATS(bcache7, &shards[7].lock, "block cache 7");

static volatile bool enabled = true;
static volatile bool write_back = true; /* false: every write goes to the disk at once */

/* Read-ahead: per disk, a few places it is being read in order. A miss
   where one of them goes on means more will be wanted: read more blocks at
   once, twice as many each time, up to READ_AHEAD_MAX. */
#define READ_AHEAD_MAX 16
#define STREAMS 4
struct stream {
    uint64_t next;                      /* the first block not asked for yet; 0: unused */
    uint32_t size;                      /* how many were read ahead last time */
};
static struct {
    struct lock lock;
    struct stream stream[STREAMS];
    int replace;                        /* which goes for a new one */
} readers[BLOCKDEV_MAX];

static struct thread *volatile flusher_thread;
static volatile bool flush_soon;        /* much is waiting: do not wait 2 seconds */

static struct shard *shard_of(int drive, uint64_t block) {
    return &shards[(block / RUN + (uint32_t)drive * 3) % SHARDS];
}

static struct entry **chain(struct shard *s, int drive, uint64_t block) {
    uint32_t h = ((uint32_t)block * 2654435761u) ^ (uint32_t)(block >> 32);     /* Knuth's multiplier */
    return &s->hash[((h >> 16) ^ (uint32_t)drive) & (SHARD_HASH - 1)];
}

/* ---- With the shard's lock held -------------------------------------------- */

static struct entry *lookup(struct shard *s, int drive, uint64_t block) {
    for (struct entry *e = *chain(s, drive, block); e; e = e->hash_next) {
        if (e->block == block && e->drive == drive) return e;
    }
    return NULL;
}

static void unlink_lru(struct shard *s, struct entry *e) {
    if (e->newer) e->newer->older = e->older;
    else s->newest = e->older;
    if (e->older) e->older->newer = e->newer;
    else s->oldest = e->newer;
}

static void push_newest(struct shard *s, struct entry *e) {
    e->newer = NULL;
    e->older = s->newest;
    if (s->newest) s->newest->newer = e;
    else s->oldest = e;
    s->newest = e;
}

static void insert(struct shard *s, struct entry *e, int drive, uint64_t block) {
    e->drive = drive;
    e->block = block;
    e->cached = true;
    e->valid = e->dirty = e->busy = e->ahead_mark = false;
    e->pins = e->mapped = 0;
    struct entry **head = chain(s, drive, block);
    e->hash_next = *head;
    *head = e;
    push_newest(s, e);
    s->used++;
}

/* Take `e` out of the hash table and the LRU list. */
static void forget(struct shard *s, struct entry *e) {
    struct entry **link = chain(s, e->drive, e->block);
    while (*link != e) link = &(*link)->hash_next;
    *link = e->hash_next;
    unlink_lru(s, e);
    e->cached = false;
    s->used--;
}

/* A free entry's page goes back if a program still maps it (it keeps it),
   so that the next block gets one of its own. */
static bool give_page(struct entry *e) {
    if (e->data) {
        uint64_t frame = (uint64_t)e->data - hhdm_offset;
        if (!pmm_page_shared(frame)) return true;
        pmm_page_put(frame);
        e->data = NULL;
    }
    uint64_t frame = pmm_alloc_page_for(PAGE_FILE);
    if (frame == 0) return false;
    e->data = phys_to_virt(frame);
    return true;
}

static void to_free_list(struct shard *s, struct entry *e) {
    e->older = s->free_list;
    s->free_list = e;
}

/* Set or clear `dirty`, and count. */
static void set_dirty(struct shard *s, struct entry *e, bool dirty) {
    if (e->dirty == dirty) return;
    e->dirty = dirty;
    if (dirty) s->dirty++;
    else s->dirty--;
}

/* An entry with a page to fill, out of the table: a free one, a new one,
   or the oldest block's that nobody uses. If that one must be written
   first, it comes back in *write_first instead (still in the table). Both
   NULL: everything is in use, or there is no memory. */
static struct entry *take_entry(struct shard *s, struct entry **write_first) {
    *write_first = NULL;
    struct entry *e = s->free_list;
    if (e && give_page(e)) {
        s->free_list = e->older;
        return e;
    }
    if (s->never_used < SHARD_ENTRIES && give_page(&s->entries[s->never_used])) {
        return &s->entries[s->never_used++];
    }
    for (e = s->oldest; e; e = e->newer) {
        if (e->pins > 0 || e->busy || e->mapped > 0) continue;
        if (e->dirty) {
            *write_first = e;
            return NULL;
        }
        if (!give_page(e)) {                /* a program keeps its page, and there is no other */
            if (e->data) continue;
            forget(s, e);
            to_free_list(s, e);
            return NULL;
        }
        forget(s, e);
        s->stats.evictions++;
        return e;
    }
    return NULL;
}

/* ---- Having a block to oneself --------------------------------------------- */

/* Pin `e` and wait until it is ours alone. Shard lock held. */
static void make_busy(struct shard *s, struct entry *e, struct blockdev *disk) {
    struct thread *me = thread_current();
    e->pins++;
    uint64_t start = tsc_now();
    while (e->busy) {
        wait_queue_add(&s->waiters, me);
        lock_release(&s->lock);
        blockdev_doze(disk, start);
        lock_acquire(&s->lock);
        wait_queue_remove(&s->waiters, me);
    }
    e->busy = true;
}

/* Let it go, and drop it if it holds nothing. Shard lock held; also from
   an interrupt. */
static void end_busy(struct shard *s, struct entry *e) {
    e->busy = false;
    e->pins--;
    if (!e->valid && e->pins == 0 && e->mapped == 0) {
        forget(s, e);
        to_free_list(s, e);
    }
    wait_queue_wake_all(&s->waiters);
}

static void release(struct entry *e) {
    struct shard *s = shard_of(e->drive, e->block);
    lock_acquire(&s->lock);
    end_busy(s, e);
    lock_release(&s->lock);
}

/* Write a block we have busy to the disk. False if the disk refused: the
   change is lost then, and the disk layer has said so. */
static bool write_out(struct blockdev *disk, struct entry *e) {
    struct shard *s = shard_of(e->drive, e->block);
    bool ok = blockdev_transfer(disk, true, e->block * BCACHE_BLOCK_SECTORS, BCACHE_BLOCK_SECTORS, e->data);
    lock_acquire(&s->lock);
    if (e->dirty) s->stats.written_back++;
    set_dirty(s, e, false);
    s->stats.writes += BCACHE_BLOCK_SECTORS;
    lock_release(&s->lock);
    return ok;
}

/* The entry for a block, ours alone; made if it is not cached (then not
   valid: fill it) unless `only_cached`. NULL if there is none, or no
   memory for one. *hit: it was there. */
static struct entry *acquire(struct blockdev *disk, uint64_t block, bool only_cached, bool *hit) {
    struct shard *s = shard_of(disk->index, block);
    lock_acquire(&s->lock);
    for (;;) {
        struct entry *e = lookup(s, disk->index, block);
        if (e) {
            make_busy(s, e, disk);
            unlink_lru(s, e);
            push_newest(s, e);
            *hit = e->valid;
            lock_release(&s->lock);
            return e;
        }
        *hit = false;
        if (only_cached) break;
        struct entry *write_first;
        e = take_entry(s, &write_first);
        if (e) {
            insert(s, e, disk->index, block);
            e->pins = 1;
            e->busy = true;
            lock_release(&s->lock);
            return e;
        }
        if (write_first) {
            struct blockdev *its_disk = blockdev_get(write_first->drive);
            make_busy(s, write_first, its_disk);        /* it is not busy: does not wait */
            lock_release(&s->lock);
            write_out(its_disk, write_first);
            lock_acquire(&s->lock);
            end_busy(s, write_first);
            continue;                                   /* much may have changed: look again */
        }
        if (s->used == 0) break;                        /* no memory at all */
        /* Everything is in use this moment: that passes. Sleep until then: a
           page fault comes here with interrupts off, and if it only gave
           way to others, a lone CPU would never see the disk's interrupt
           that ends the use. */
        wait_queue_add(&s->waiters, thread_current());
        lock_release(&s->lock);
        thread_block_timeout(1000000);
        lock_acquire(&s->lock);
        wait_queue_remove(&s->waiters, thread_current());
        if (pmm_free_frames() == 0) break;
    }
    lock_release(&s->lock);
    return NULL;
}

/* Fill a block we have busy from the disk, if it is not valid. */
static bool fill(struct blockdev *disk, struct entry *e) {
    if (e->valid) return true;
    e->valid = blockdev_transfer(disk, false, e->block * BCACHE_BLOCK_SECTORS, BCACHE_BLOCK_SECTORS, e->data);
    return e->valid;
}

/* Before we change a block that programs have mapped privately (their
   program's own pages, a MAP_PRIVATE file): they keep the page as it is,
   and the cache goes on with a copy. A shared mapping is meant to see
   the change. False if there is no memory for the copy. */
static bool own_page(struct entry *e) {
    uint64_t old = (uint64_t)e->data - hhdm_offset;
    if (e->mapped > 0 || !pmm_page_shared(old)) return true;
    uint64_t frame = pmm_alloc_page_for(PAGE_FILE);
    if (frame == 0) return false;
    memcpy(phys_to_virt(frame), e->data, BCACHE_BLOCK_SIZE);
    e->data = phys_to_virt(frame);
    pmm_page_put(old);
    return true;
}

/* ---- Reading ahead ------------------------------------------------------------ */

/* From the disk's interrupt: blocks read ahead have come (or not: then
   whoever wants one reads it again, and gets the error). */
static void ahead_finished(struct blk_request *r) {
    for (int i = 0; i < r->items; i++) {
        struct entry *e = r->item[i];
        struct shard *s = shard_of(e->drive, e->block);
        lock_acquire(&s->lock);
        e->valid = r->ok;
        if (r->ok) s->stats.read_ahead++;
        end_busy(s, e);
        lock_release(&s->lock);
    }
    blockdev_request_put(r);
}

/* Start reading up to `count` blocks from `block` on into the cache, as one
   request, without waiting for it. Stops at a block that is cached, or for
   which there is no room without waiting. Returns how many it asked for. */
static uint32_t start_reading(struct blockdev *disk, uint64_t block, uint32_t count) {
    uint64_t total = disk->sectors / BCACHE_BLOCK_SECTORS;
    if (block >= total) return 0;
    if (count > total - block) count = (uint32_t)(total - block);
    if (count > disk->max_sectors / BCACHE_BLOCK_SECTORS) count = disk->max_sectors / BCACHE_BLOCK_SECTORS;
    struct blk_request *r = count ? blockdev_request_get(disk, false) : NULL;
    if (r == NULL) return 0;
    for (uint32_t i = 0; i < count; i++) {
        struct shard *s = shard_of(disk->index, block + i);
        struct entry *write_first, *e = NULL;
        lock_acquire(&s->lock);
        if (lookup(s, disk->index, block + i) == NULL) e = take_entry(s, &write_first);
        if (e) {
            insert(s, e, disk->index, block + i);
            e->pins = 1;
            e->busy = true;
            e->ahead_mark = i == 0;
        }
        lock_release(&s->lock);
        if (e == NULL) break;
        if (!blockdev_request_add(r, e->data, BCACHE_BLOCK_SIZE)) {
            release(e);
            break;
        }
        r->item[r->items++] = e;
    }
    uint32_t asked = (uint32_t)r->items;
    if (asked == 0) {
        blockdev_request_put(r);
        return 0;
    }
    r->op = BLK_READ;
    r->lba = block * BCACHE_BLOCK_SECTORS;
    r->count = asked * BCACHE_BLOCK_SECTORS;
    r->finished = ahead_finished;
    blockdev_submit(r);
    return asked;
}

/* `block` was wanted, and was a miss, or the first of those read ahead last
   (marked): if the disk is being read in order there, start on the next. A
   marked block starts the next lot while the last is still unused, so a
   steady reader never waits. */
static void read_ahead(struct blockdev *disk, uint64_t block, bool marked) {
    if (disk->index < 0 || disk->index >= BLOCKDEV_MAX) return;
    struct lock *lock = &readers[disk->index].lock;
    struct stream *all = readers[disk->index].stream, *found = NULL;
    uint64_t from = 0;
    uint32_t size = 0;
    lock_acquire(lock);
    for (int i = 0; i < STREAMS && found == NULL; i++) {
        struct stream *st = &all[i];
        if (st->next == 0) continue;
        if (marked ? block < st->next && st->next - block <= READ_AHEAD_MAX
                   : block >= st->next && block - st->next <= READ_AHEAD_MAX) found = st;
    }
    if (found) {
        size = found->size ? found->size * 2 : 2;
        if (size > READ_AHEAD_MAX) size = READ_AHEAD_MAX;
        from = marked ? found->next : block + 1;
        found->size = size;
        found->next = from + size;
    } else if (!marked) {
        all[readers[disk->index].replace] = (struct stream){ block + 1, 0 };
        readers[disk->index].replace = (readers[disk->index].replace + 1) % STREAMS;
    }
    lock_release(lock);
    if (found == NULL) return;
    uint32_t asked = start_reading(disk, from, size);
    if (asked < size) {
        lock_acquire(lock);
        if (found->next == from + size) found->next = from + asked;
        lock_release(lock);
    }
}

/* ---- Reading and writing ------------------------------------------------ */

/* Go through [lba, lba + count) block by block. */
struct part {
    uint64_t block;
    uint32_t offset, sectors;           /* within the block */
    bool whole_on_disk;                 /* false: the disk ends inside this block */
};

static struct part part_at(const struct blockdev *disk, uint64_t sector, uint64_t end) {
    struct part p = { sector / BCACHE_BLOCK_SECTORS, (uint32_t)(sector % BCACHE_BLOCK_SECTORS), 0, false };
    p.sectors = BCACHE_BLOCK_SECTORS - p.offset;
    if (p.sectors > end - sector) p.sectors = (uint32_t)(end - sector);
    p.whole_on_disk = (p.block + 1) * BCACHE_BLOCK_SECTORS <= disk->sectors;
    return p;
}

bool bcache_read(struct blockdev *disk, uint64_t lba, uint32_t count, void *buffer) {
    uint8_t *out = buffer;
    uint64_t end = lba + count;
    for (uint64_t sector = lba; sector < end; ) {
        struct part p = part_at(disk, sector, end);
        bool hit = false;
        struct entry *e = p.whole_on_disk ? acquire(disk, p.block, !enabled, &hit) : NULL;
        if (e == NULL) {
            /* The disk's last, partial block, no memory, or the cache is off:
               read past it. */
            if (!blockdev_transfer(disk, false, sector, p.sectors, out)) return false;
        } else {
            bool ok = fill(disk, e);
            if (ok) memcpy(out, e->data + p.offset * SECTOR_SIZE, p.sectors * SECTOR_SIZE);
            struct shard *s = shard_of(e->drive, e->block);
            lock_acquire(&s->lock);
            if (hit) s->stats.hits++;
            else s->stats.misses++;
            bool marked = e->ahead_mark;
            e->ahead_mark = false;
            end_busy(s, e);
            lock_release(&s->lock);
            if (!ok) return false;
            if (!hit || marked) read_ahead(disk, p.block, marked);
        }
        out += p.sectors * SECTOR_SIZE;
        sector += p.sectors;
    }
    return true;
}

/* Change part of one block (item 3): in the cache, marked dirty, for
   bcache_flush or an eviction to put on the disk; or with write-through, on
   the disk too before we return. A write to part of a block that is not
   cached reads the block first. */
static bool write_part(struct blockdev *disk, const struct part *p, uint64_t sector, const uint8_t *in) {
    bool hit = false;
    struct entry *e = p->whole_on_disk ? acquire(disk, p->block, !enabled, &hit) : NULL;
    if (e == NULL) return blockdev_transfer(disk, true, sector, p->sectors, (void *)in);
    if ((p->sectors < BCACHE_BLOCK_SECTORS && !fill(disk, e)) || !own_page(e)) {
        release(e);
        return false;
    }
    memcpy(e->data + p->offset * SECTOR_SIZE, in, p->sectors * SECTOR_SIZE);
    struct shard *s = shard_of(e->drive, e->block);
    lock_acquire(&s->lock);
    e->valid = true;
    set_dirty(s, e, true);
    bool many = s->dirty > SHARD_ENTRIES / 2;
    lock_release(&s->lock);
    bool ok = true;
    if (!write_back || !enabled) {
        ok = write_out(disk, e);
        if (!ok) e->valid = false;      /* nobody knows what the disk holds now */
    } else if (many && !__atomic_exchange_n(&flush_soon, true, __ATOMIC_ACQ_REL)) {
        struct thread *t = flusher_thread;
        if (t) thread_unblock(t);
    }
    release(e);
    return ok;
}

bool bcache_write(struct blockdev *disk, uint64_t lba, uint32_t count, const void *buffer) {
    const uint8_t *in = buffer;
    uint64_t end = lba + count;
    for (uint64_t sector = lba; sector < end; ) {
        struct part p = part_at(disk, sector, end);
        if (!write_part(disk, &p, sector, in)) return false;
        in += p.sectors * SECTOR_SIZE;
        sector += p.sectors;
    }
    return true;
}

/* ---- Writing back ------------------------------------------------------------- */

/* Sort entries by disk and block, so a flush writes in order. */
static void sort_entries(struct entry **list, int n) {
    for (int gap = n / 2; gap > 0; gap /= 2) {                 /* Shell sort */
        for (int i = gap; i < n; i++) {
            struct entry *e = list[i];
            int j = i;
            while (j >= gap && (list[j - gap]->drive > e->drive ||
                   (list[j - gap]->drive == e->drive && list[j - gap]->block > e->block))) {
                list[j] = list[j - gap];
                j -= gap;
            }
            list[j] = e;
        }
    }
}

#define FLUSH_REQUESTS 16               /* under way at once */
static struct mutex flush_lock;         /* one flush at a time: guards this list */
static struct entry *flush_list[BCACHE_CAPACITY];

/* Wait for one of a flush's requests, and settle its blocks. What the disk
   refused is tried again by itself, with everything blockdev_transfer does
   about errors. */
static bool settle(struct blk_request *r) {
    struct blockdev *disk = r->disk;
    bool ok = blockdev_wait(r), all = true;
    if (!ok) {
        __atomic_add_fetch(&disk->retries, 1, __ATOMIC_RELAXED);
        if (disk->ops->reset && !disk->gone) disk->ops->reset(disk);
    }
    for (int i = 0; i < r->items; i++) {
        struct entry *e = r->item[i];
        struct shard *s = shard_of(e->drive, e->block);
        if (!ok) {
            all = write_out(disk, e) && all;
        } else {
            lock_acquire(&s->lock);
            set_dirty(s, e, false);
            s->stats.written_back++;
            s->stats.writes += BCACHE_BLOCK_SECTORS;
            lock_release(&s->lock);
        }
        release(e);
    }
    blockdev_request_put(r);
    return all;
}

/* How many of a disk's requests a flush may have at once. */
static int flush_limit(const struct blockdev *disk) {
    int limit = disk->ops->submit ? disk->depth / 2 : disk->depth - 1;
    return limit < FLUSH_REQUESTS ? limit : FLUSH_REQUESTS;
}

/* Write the changed blocks of `disk` (NULL: of every disk): blocks next to
   each other in one request, and several requests at once. */
static bool flush(const struct blockdev *only) {
    mutex_lock(&flush_lock);
    int n = 0;
    for (int i = 0; i < SHARDS; i++) {
        struct shard *s = &shards[i];
        lock_acquire(&s->lock);
        for (struct entry *e = s->dirty ? s->newest : NULL; e; e = e->older) {
            if (!e->dirty || (only && e->drive != only->index)) continue;
            e->pins++;                                  /* it stays where it is */
            flush_list[n++] = e;
        }
        lock_release(&s->lock);
    }
    sort_entries(flush_list, n);

    struct blk_request *sent[FLUSH_REQUESTS], *r = NULL;
    int first = 0, count = 0;                           /* a ring of requests under way */
    bool ok = true;
    for (int i = 0; i < n; i++) {
        struct entry *e = flush_list[i];
        struct blockdev *disk = blockdev_get(e->drive);
        struct shard *s = shard_of(e->drive, e->block);
        /* Does it go on where the request being made ends? If not, send that
           before anything that may wait. */
        bool joins = r && r->disk == disk && r->items < BLK_MAX_PIECES - 1 &&
                     (uint32_t)(r->items + 1) * BCACHE_BLOCK_SECTORS <= disk->max_sectors &&
                     e->block == r->lba / BCACHE_BLOCK_SECTORS + (uint64_t)r->items;
        if (r && !joins) {
            r->count = (uint32_t)r->items * BCACHE_BLOCK_SECTORS;
            blockdev_submit(r);
            sent[(first + count++) % FLUSH_REQUESTS] = r;
            r = NULL;
        }
        lock_acquire(&s->lock);
        make_busy(s, e, disk);
        e->pins--;                                      /* make_busy's own is enough */
        bool dirty = e->dirty;
        if (!dirty) end_busy(s, e);                     /* somebody wrote it meanwhile */
        lock_release(&s->lock);
        if (!dirty) continue;
        if (r && e->block != r->lba / BCACHE_BLOCK_SECTORS + (uint64_t)r->items) {
            r->count = (uint32_t)r->items * BCACHE_BLOCK_SECTORS;      /* one before it was skipped */
            blockdev_submit(r);
            sent[(first + count++) % FLUSH_REQUESTS] = r;
            r = NULL;
        }
        if (flush_limit(disk) < 1) {
            ok = write_out(disk, e) && ok;
            release(e);
            continue;
        }
        if (r == NULL) {
            for (; count >= flush_limit(disk); count--, first = (first + 1) % FLUSH_REQUESTS) {
                ok = settle(sent[first]) && ok;
            }
            r = blockdev_request_get(disk, true);
            r->op = BLK_WRITE;
            r->lba = e->block * BCACHE_BLOCK_SECTORS;
        }
        blockdev_request_add(r, e->data, BCACHE_BLOCK_SIZE);
        r->item[r->items++] = e;
    }
    if (r) {
        r->count = (uint32_t)r->items * BCACHE_BLOCK_SECTORS;
        blockdev_submit(r);
        sent[(first + count++) % FLUSH_REQUESTS] = r;
    }
    for (; count > 0; count--, first = (first + 1) % FLUSH_REQUESTS) ok = settle(sent[first]) && ok;
    mutex_unlock(&flush_lock);
    return ok;
}

bool bcache_flush(struct blockdev *disk) {
    return flush(disk);
}

bool bcache_flush_all(void) {
    return flush(NULL);
}

bool bcache_set_write_back(bool on) {
    write_back = on;
    return on || bcache_flush_all();    /* writes from now on go through already */
}

/* The flusher thread: changed blocks reach the disk within about
   FLUSH_SECONDS, and the file systems are committed or marked clean again
   (vfs_commit), so a crash loses at most that much. When much of the cache is waiting it
   starts at once, so that writers find clean blocks to use again and need
   not wait for the disk themselves. */
#define FLUSH_SECONDS 2

static void flusher(void *arg) {
    (void)arg;
    flusher_thread = thread_current();
    uint64_t synced = tsc_now();
    for (;;) {
        uint64_t passed = tsc_to_us(tsc_now() - synced), wait = FLUSH_SECONDS * 1000000ull;
        if (passed < wait && !flush_soon) thread_block_timeout((wait - passed) * 1000);
        if (__atomic_exchange_n(&flush_soon, false, __ATOMIC_ACQ_REL)) bcache_flush_all();
        if (tsc_to_us(tsc_now() - synced) < wait) continue;
        /* Even with nothing waiting here (write-through), a file system
           that changed is marked "not clean" until a sync: do one. A
           file system with no changes returns at once. */
        vfs_commit();
        bcache_flush_all();
        synced = tsc_now();
    }
}

void bcache_start_flusher(void) {
    thread_create("bflush", flusher, NULL);
}

/* ---- Pages that programs map (item 83) ---------------------------------------- */

uint64_t bcache_map(struct blockdev *disk, uint64_t lba, bool shared, uint32_t valid_bytes) {
    uint64_t block = lba / BCACHE_BLOCK_SECTORS;
    if (!enabled || lba % BCACHE_BLOCK_SECTORS || (block + 1) * BCACHE_BLOCK_SECTORS > disk->sectors) return 0;
    bool hit;
    struct entry *e = acquire(disk, block, false, &hit);
    if (e == NULL) return 0;
    struct shard *s = shard_of(e->drive, e->block);
    uint64_t frame = 0;
    bool ok = fill(disk, e);
    /* A shared mapping writes to the page: not one that others have mapped
       privately. */
    if (ok && shared) ok = own_page(e);
    if (ok && shared && valid_bytes < BCACHE_BLOCK_SIZE) {
        memset(e->data + valid_bytes, 0, BCACHE_BLOCK_SIZE - valid_bytes);
    }
    lock_acquire(&s->lock);
    if (hit) s->stats.hits++;
    else s->stats.misses++;
    bool marked = e->ahead_mark;
    e->ahead_mark = false;
    if (ok && (!shared || s->mapped < MAPPED_MAX)) {
        frame = (uint64_t)e->data - hhdm_offset;
        pmm_page_share(frame);
        if (shared) {
            e->mapped++;
            s->mapped++;
        }
    }
    end_busy(s, e);
    lock_release(&s->lock);
    if (ok && (!hit || marked)) read_ahead(disk, block, marked);
    return frame;
}

/* The entry that a shared mapping shows as `frame`, busy; or NULL if the
   cache has let go of it (bcache_unmap_blocks). */
static struct entry *acquire_mapped(struct blockdev *disk, uint64_t lba, uint64_t frame) {
    bool hit;
    struct entry *e = acquire(disk, lba / BCACHE_BLOCK_SECTORS, true, &hit);
    if (e == NULL) return NULL;
    if (e->mapped > 0 && (uint64_t)e->data - hhdm_offset == frame) return e;
    release(e);
    return NULL;
}

bool bcache_mapped_written(struct blockdev *disk, uint64_t lba, uint64_t frame, uint32_t valid_bytes) {
    struct entry *e = acquire_mapped(disk, lba, frame);
    if (e == NULL) return false;
    if (valid_bytes < BCACHE_BLOCK_SIZE) memset(e->data + valid_bytes, 0, BCACHE_BLOCK_SIZE - valid_bytes);
    struct shard *s = shard_of(e->drive, e->block);
    lock_acquire(&s->lock);
    set_dirty(s, e, true);
    end_busy(s, e);
    lock_release(&s->lock);
    return true;
}

void bcache_unmap(struct blockdev *disk, uint64_t lba, uint64_t frame) {
    uint64_t block = lba / BCACHE_BLOCK_SECTORS;
    struct shard *s = shard_of(disk->index, block);
    lock_acquire(&s->lock);
    /* Not there, or with another page: the file has let go of the block. */
    struct entry *e = lookup(s, disk->index, block);
    if (e && e->mapped > 0 && (uint64_t)e->data - hhdm_offset == frame) {
        e->mapped--;
        s->mapped--;
        if (!e->valid && !e->busy && e->pins == 0 && e->mapped == 0) {
            forget(s, e);
            to_free_list(s, e);
        }
    }
    lock_release(&s->lock);
}

void bcache_unmap_blocks(struct blockdev *disk, uint64_t lba, uint32_t count) {
    uint64_t last = (lba + count - 1) / BCACHE_BLOCK_SECTORS;
    for (uint64_t block = lba / BCACHE_BLOCK_SECTORS; block <= last; block++) {
        struct shard *s = shard_of(disk->index, block);
        if (__atomic_load_n(&s->mapped, __ATOMIC_ACQUIRE) == 0) continue;
        bool hit;
        struct entry *e = acquire(disk, block, true, &hit);
        if (e == NULL) continue;
        lock_acquire(&s->lock);
        s->mapped -= (uint64_t)e->mapped;
        e->mapped = 0;                  /* now own_page gives the next writer its own copy */
        end_busy(s, e);
        lock_release(&s->lock);
    }
}

/* ---- Control ------------------------------------------------------------ */

void bcache_drop(void) {
    bcache_flush_all();                 /* changes are not dropped */
    for (int i = 0; i < SHARDS; i++) {
        struct shard *s = &shards[i];
        lock_acquire(&s->lock);
        for (struct entry *e = s->oldest, *next; e; e = next) {
            next = e->newer;
            if (e->pins > 0 || e->busy || e->dirty || e->mapped > 0) continue;     /* in use right now */
            forget(s, e);
            to_free_list(s, e);
        }
        lock_release(&s->lock);
    }
}

void bcache_forget_disk(struct blockdev *disk) {
    for (int i = 0; i < SHARDS; i++) {
        struct shard *s = &shards[i];
        lock_acquire(&s->lock);
        for (struct entry *e = s->oldest; e; ) {
            struct entry *next = e->newer;
            if (e->drive == disk->index) {
                if (e->pins > 0 || e->busy) {
                    /* The flusher has it, or an eviction. Their transfer fails
                       at once. The list may have changed then: start again. */
                    lock_release(&s->lock);
                    thread_sleep(1);
                    lock_acquire(&s->lock);
                    e = s->oldest;
                    continue;
                }
                set_dirty(s, e, false);
                s->mapped -= (uint64_t)e->mapped;       /* programs keep the page they see */
                e->mapped = 0;
                e->valid = false;
                forget(s, e);
                to_free_list(s, e);
            }
            e = next;
        }
        lock_release(&s->lock);
    }
    /* Another disk may get this number. */
    lock_acquire(&readers[disk->index].lock);
    memset(readers[disk->index].stream, 0, sizeof(readers[disk->index].stream));
    lock_release(&readers[disk->index].lock);
}

void bcache_enable(bool on) {
    enabled = on;
    /* Off: what is mapped stays, and is kept up to date; the rest goes, so
       that turning it back on starts from a known state. */
    if (!on) bcache_drop();
}

void bcache_get_stats(struct bcache_stats *out) {
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < SHARDS; i++) {
        struct shard *s = &shards[i];
        lock_acquire(&s->lock);
        out->hits += s->stats.hits;
        out->misses += s->stats.misses;
        out->evictions += s->stats.evictions;
        out->writes += s->stats.writes;
        out->written_back += s->stats.written_back;
        out->read_ahead += s->stats.read_ahead;
        out->used += s->used;
        for (uint32_t n = 0; n < (uint32_t)s->never_used; n++) out->pages += s->entries[n].data != NULL;
        out->dirty += s->dirty;
        out->mapped += s->mapped;
        lock_release(&s->lock);
    }
    out->capacity = BCACHE_CAPACITY;
    out->enabled = enabled;
    out->write_back = write_back;
}
