#include "journal.h"
#include "blockdev.h"
#include "heap.h"
#include "lock.h"
#include "print.h"
#include "string.h"

/* ---- What is on the disk: big-endian numbers ----------------------------- */

#define MAGIC            0xC03B3998u
#define TYPE_DESCRIPTOR  1              /* says where the blocks after it belong */
#define TYPE_COMMIT      2              /* the transaction is complete */
#define TYPE_SUPER_V1    3
#define TYPE_SUPER_V2    4
#define TYPE_REVOKE      5              /* blocks not to replay from earlier transactions */
#define HEADER_BYTES     12             /* magic, type, sequence number */

/* The journal's superblock, its block 0: byte offsets. */
#define SB_BLOCK_SIZE    12
#define SB_LENGTH        16
#define SB_FIRST         20             /* the log's first block */
#define SB_SEQUENCE      24             /* the first transaction to expect there */
#define SB_START         28             /* where it starts; 0: nothing to replay */
#define SB_INCOMPAT      40
#define SB_UUID          48
#define SB_BYTES         1024
#define INCOMPAT_REVOKE  0x1            /* it may hold revoke blocks */

/* A descriptor's tags: block number, flags, and after the first the
   journal's UUID (16 bytes). */
#define TAG_BYTES        8
#define TAG_ESCAPED      0x1            /* the block began with MAGIC: put it back */
#define TAG_SAME_UUID    0x2            /* no UUID follows */
#define TAG_LAST         0x8

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* ---- The journal in memory ------------------------------------------------- */

/* A block of the running transaction, as it will be. */
struct buffer {
    uint32_t block;
    uint8_t *data;
    struct buffer *hash_next;           /* or the next free one */
    struct buffer *newer, *older;       /* all of the transaction's */
};

static uint64_t buffers_everywhere;     /* of all journals, for /proc/meminfo */

#define HASH_SIZE  128                  /* a power of two */
#define CAPACITY_MAX 1024               /* blocks: 4 MiB of memory at most */

struct journal {
    struct blockdev *disk;
    uint32_t block_size;
    uint32_t sectors;                   /* per block */
    uint32_t fs_blocks;
    uint32_t *map;                      /* where the journal's blocks are on the disk */
    uint32_t length, first;             /* the log is blocks first .. length - 1, a ring */
    uint32_t next;                      /* where the next transaction goes */
    uint32_t sequence;                  /* and its number */
    uint8_t *super;                     /* the journal's block 0 */
    uint8_t *scratch;                   /* one block */

    uint32_t capacity;
    uint32_t reserved;                  /* room promised to changes under way */
    uint32_t buffers;                   /* made so far, used and free */
    uint64_t commits;
    bool failed;

    /* Guards what follows: journal_read comes at any time. Held while one
       block is copied. */
    struct lock lock;
    struct buffer *hash[HASH_SIZE];
    struct buffer *newest;
    struct buffer *free;
    uint32_t used;
};

static bool read_block(struct journal *j, uint32_t block, void *data) {
    if (block >= j->fs_blocks) return false;
    return blockdev_read(j->disk, (uint64_t)block * j->sectors, j->sectors, data);
}

static bool write_block(struct journal *j, uint32_t block, const void *data) {
    if (block >= j->fs_blocks) return false;
    return blockdev_write(j->disk, (uint64_t)block * j->sectors, j->sectors, data);
}

/* The log is a ring. */
static uint32_t after(const struct journal *j, uint32_t position) {
    return position + 1 < j->length ? position + 1 : j->first;
}

static uint32_t tags_per_block(const struct journal *j) {
    return (j->block_size - HEADER_BYTES - 16) / TAG_BYTES;
}

static void put_header(uint8_t *block, uint32_t type, uint32_t sequence) {
    put32(block, MAGIC);
    put32(block + 4, type);
    put32(block + 8, sequence);
}

/* Say in the journal's superblock that the log starts with transaction
   `sequence` at `start` (0: it is empty). */
static bool write_super(struct journal *j, uint32_t sequence, uint32_t start) {
    put32(j->super + SB_SEQUENCE, sequence);
    put32(j->super + SB_START, start);
    return write_block(j, j->map[0], j->super);
}

struct journal *journal_open(struct blockdev *disk, uint32_t block_size, uint32_t fs_blocks,
                             uint32_t *map, uint32_t length, const char **problem) {
    struct journal *j = kmalloc(sizeof(*j));
    *problem = "no memory for its journal";
    if (j == NULL) {
        kfree(map);
        return NULL;
    }
    memset(j, 0, sizeof(*j));
    j->disk = disk;
    j->block_size = block_size;
    j->sectors = block_size / SECTOR_SIZE;
    j->fs_blocks = fs_blocks;
    j->map = map;
    j->super = kmalloc(block_size);
    j->scratch = kmalloc(block_size);
    if (j->super == NULL || j->scratch == NULL) goto fail;

    *problem = "its journal is damaged";
    if (length == 0 || !read_block(j, map[0], j->super)) goto fail;
    uint32_t type = get32(j->super + 4);
    if (get32(j->super) != MAGIC || (type != TYPE_SUPER_V1 && type != TYPE_SUPER_V2)) goto fail;
    j->length = get32(j->super + SB_LENGTH);
    j->first = get32(j->super + SB_FIRST);
    j->sequence = get32(j->super + SB_SEQUENCE);
    if (get32(j->super + SB_BLOCK_SIZE) != block_size || j->length > length ||
        j->first == 0 || j->first >= j->length || get32(j->super + SB_START) >= j->length) goto fail;
    for (uint32_t i = 0; i < j->length; i++) if (map[i] == 0 || map[i] >= fs_blocks) goto fail;
    *problem = "its journal has features we do not know";
    if (type == TYPE_SUPER_V2 && (get32(j->super + SB_INCOMPAT) & ~INCOMPAT_REVOKE)) goto fail;

    /* A transaction takes at most half the log: the one before it stays
       there until this one is complete. Besides its blocks it needs
       descriptors and a commit block. */
    uint32_t half = (j->length - j->first) / 2;
    uint32_t extra = 2 + half / tags_per_block(j);
    j->capacity = half > extra ? half - extra : 0;
    if (j->capacity > CAPACITY_MAX) j->capacity = CAPACITY_MAX;
    j->next = j->first;
    *problem = NULL;
    return j;

fail:
    journal_close(j);
    return NULL;
}

static void free_buffers(struct buffer *b, bool by_age) {
    while (b) {
        struct buffer *next = by_age ? b->older : b->hash_next;
        __atomic_sub_fetch(&buffers_everywhere, 1, __ATOMIC_RELAXED);
        kfree(b->data);
        kfree(b);
        b = next;
    }
}

void journal_close(struct journal *j) {
    if (j == NULL) return;
    free_buffers(j->newest, true);
    free_buffers(j->free, false);
    kfree(j->map);
    kfree(j->super);
    kfree(j->scratch);
    kfree(j);
}

uint32_t journal_capacity(const struct journal *j) {
    return j->capacity;
}

uint32_t journal_used(const struct journal *j) {
    return __atomic_load_n(&j->used, __ATOMIC_ACQUIRE);
}

uint64_t journal_buffers(void) {
    return __atomic_load_n(&buffers_everywhere, __ATOMIC_RELAXED);
}

uint64_t journal_commits(const struct journal *j) {
    return j->commits;
}

/* ---- The running transaction --------------------------------------------- */

static struct buffer **chain(struct journal *j, uint32_t block) {
    return &j->hash[(block * 2654435761u >> 16) & (HASH_SIZE - 1)];     /* Knuth's multiplier */
}

/* The buffer for a block, or NULL. j->lock held. */
static struct buffer *lookup(struct journal *j, uint32_t block) {
    struct buffer *b = *chain(j, block);
    while (b && b->block != block) b = b->hash_next;
    return b;
}

enum journal_room journal_reserve(struct journal *j, uint32_t blocks) {
    if (j->used + j->reserved + blocks > j->capacity) return JOURNAL_FULL;
    /* Make the memory now: in the middle of a change it is too late. */
    while (j->buffers < j->used + j->reserved + blocks) {
        struct buffer *b = kmalloc(sizeof(*b));
        uint8_t *data = b ? kmalloc(j->block_size) : NULL;
        if (data == NULL) {
            kfree(b);
            return JOURNAL_NO_MEMORY;
        }
        b->data = data;
        lock_acquire(&j->lock);
        b->hash_next = j->free;
        j->free = b;
        lock_release(&j->lock);
        j->buffers++;
        __atomic_add_fetch(&buffers_everywhere, 1, __ATOMIC_RELAXED);
    }
    j->reserved += blocks;
    return JOURNAL_OK;
}

void journal_unreserve(struct journal *j, uint32_t blocks) {
    j->reserved -= blocks;
}

bool journal_read(struct journal *j, uint32_t block, uint32_t offset, uint32_t bytes, void *out) {
    if (journal_used(j) == 0) return false;
    lock_acquire(&j->lock);
    struct buffer *b = lookup(j, block);
    if (b) memcpy(out, b->data + offset, bytes);
    lock_release(&j->lock);
    return b != NULL;
}

bool journal_write(struct journal *j, uint32_t block, const void *data) {
    if (j->failed || block >= j->fs_blocks) return false;
    lock_acquire(&j->lock);
    struct buffer *b = lookup(j, block);
    if (b == NULL && j->free) {
        b = j->free;
        j->free = b->hash_next;
        b->block = block;
        struct buffer **head = chain(j, block);
        b->hash_next = *head;
        *head = b;
        b->newer = NULL;
        b->older = j->newest;
        if (j->newest) j->newest->newer = b;
        j->newest = b;
        __atomic_store_n(&j->used, j->used + 1, __ATOMIC_RELEASE);
    }
    if (b) memcpy(b->data, data, j->block_size);
    lock_release(&j->lock);
    if (b == NULL) kprintf_error("journal: %s: a change was bigger than it said\n", j->disk->name);
    return b != NULL;
}

/* Take a buffer out of the transaction. j->lock held. */
static void drop(struct journal *j, struct buffer *b) {
    struct buffer **link = chain(j, b->block);
    while (*link != b) link = &(*link)->hash_next;
    *link = b->hash_next;
    if (b->newer) b->newer->older = b->older;
    else j->newest = b->older;
    if (b->older) b->older->newer = b->newer;
    b->hash_next = j->free;
    j->free = b;
    __atomic_store_n(&j->used, j->used - 1, __ATOMIC_RELEASE);
}

void journal_forget(struct journal *j, uint32_t block) {
    lock_acquire(&j->lock);
    struct buffer *b = lookup(j, block);
    if (b) drop(j, b);
    lock_release(&j->lock);
}

/* ---- Committing ------------------------------------------------------------ */

/* Write the transaction's blocks to the log from *position on, a
   descriptor before every so many of them. */
static bool write_log(struct journal *j, uint32_t *position) {
    struct buffer *b = j->newest;               /* nobody changes the list now */
    uint32_t left = j->used;
    while (left > 0) {
        uint32_t count = left < tags_per_block(j) ? left : tags_per_block(j);
        uint32_t descriptor = *position;
        *position = after(j, *position);
        /* The blocks first, noting which had to be escaped; then the
           descriptor. In what order the disk writes them does not matter. */
        struct buffer *start = b;
        for (uint32_t i = 0; i < count; i++, b = b->older) {
            const uint8_t *data = b->data;
            if (get32(data) == MAGIC) {
                memcpy(j->scratch, data, j->block_size);
                memset(j->scratch, 0, 4);
                data = j->scratch;
            }
            if (!write_block(j, j->map[*position], data)) return false;
            *position = after(j, *position);
        }
        memset(j->scratch, 0, j->block_size);
        put_header(j->scratch, TYPE_DESCRIPTOR, j->sequence);
        uint8_t *tag = j->scratch + HEADER_BYTES;
        b = start;
        for (uint32_t i = 0; i < count; i++, b = b->older) {
            uint32_t flags = 0;
            if (get32(b->data) == MAGIC) flags |= TAG_ESCAPED;
            if (i > 0) flags |= TAG_SAME_UUID;
            if (i == count - 1) flags |= TAG_LAST;
            put32(tag, b->block);
            put32(tag + 4, flags);
            tag += TAG_BYTES;
            if (i == 0) {
                memcpy(tag, j->super + SB_UUID, 16);
                tag += 16;
            }
        }
        if (!write_block(j, j->map[descriptor], j->scratch)) return false;
        left -= count;
    }
    return true;
}

bool journal_commit(struct journal *j) {
    if (j->failed) return false;
    if (j->used == 0) return true;
    uint32_t position = j->next;
    /* 1. File data that the transaction points to, and the last one's
          blocks at their homes, are on the disk for good: the last one is
          no longer needed.
       2. So the journal may start with this one: it, and its blocks, are
          written. The last one's are not touched: until the disk has the
          new start, a crash replays them.
       3. The commit block makes it count.
       Between the steps, the disk must finish what it has. */
    bool ok = blockdev_flush(j->disk) &&
              write_super(j, j->sequence, j->next) && write_log(j, &position) &&
              blockdev_flush(j->disk);
    if (ok) {
        memset(j->scratch, 0, j->block_size);
        put_header(j->scratch, TYPE_COMMIT, j->sequence);
        ok = write_block(j, j->map[position], j->scratch) && blockdev_flush(j->disk);
    }
    /* 4. The blocks may go to their homes, whenever the cache likes. */
    for (struct buffer *b = j->newest; b && ok; b = b->older) ok = write_block(j, b->block, b->data);
    if (!ok) {
        j->failed = true;
        if (!blockdev_gone(j->disk)) kprintf_error("journal: %s: cannot commit\n", j->disk->name);
        return false;
    }
    lock_acquire(&j->lock);
    while (j->newest) drop(j, j->newest);
    lock_release(&j->lock);
    j->next = after(j, position);
    j->sequence++;
    j->commits++;
    return true;
}

bool journal_finish(struct journal *j) {
    if (j->failed) return false;
    if (get32(j->super + SB_START) == 0) return true;
    if (!blockdev_flush(j->disk) || !write_super(j, j->sequence, 0) || !blockdev_flush(j->disk)) {
        j->failed = true;
        return false;
    }
    j->next = j->first;
    return true;
}

/* ---- Replaying -------------------------------------------------------------- */

/* Blocks that a transaction revoked: copies from it or an earlier one are
   out of date (Linux writes these; we never do, because we never keep more
   than one transaction that counts). */
struct revoked {
    uint32_t block, sequence;
};
struct replay {
    struct revoked *revoked;
    uint32_t count, room;
    uint32_t end;                       /* the first transaction that is not complete */
    uint32_t written;
};

/* Is transaction a before b? Their numbers may wrap around. */
static bool before(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) < 0;
}

static bool note_revoked(struct journal *j, struct replay *r, const uint8_t *data, uint32_t sequence) {
    uint32_t bytes = get32(data + HEADER_BYTES);
    if (bytes > j->block_size) return false;
    for (uint32_t at = HEADER_BYTES + 4; at + 4 <= bytes; at += 4) {
        if (r->count == r->room) {
            uint32_t room = r->room ? r->room * 2 : 64;
            struct revoked *more = kmalloc(room * sizeof(*more));
            if (more == NULL) return false;
            if (r->count) memcpy(more, r->revoked, r->count * sizeof(*more));
            kfree(r->revoked);
            r->revoked = more;
            r->room = room;
        }
        r->revoked[r->count++] = (struct revoked){ get32(data + at), sequence };
    }
    return true;
}

static bool is_revoked(const struct replay *r, uint32_t block, uint32_t sequence) {
    for (uint32_t i = 0; i < r->count; i++) {
        if (r->revoked[i].block == block && !before(r->revoked[i].sequence, sequence)) return true;
    }
    return false;
}

/* Go through the log. SCAN finds where the complete transactions end,
   REVOKE collects what they revoke, REPLAY copies their blocks home. */
enum pass { SCAN, REVOKE, REPLAY };

static bool go_through(struct journal *j, struct replay *r, enum pass pass, uint8_t *descriptor, uint8_t *data) {
    uint32_t position = get32(j->super + SB_START), sequence = get32(j->super + SB_SEQUENCE);
    uint32_t seen = 0;                                  /* never go round the ring twice */
    while (seen < j->length && (pass == SCAN || before(sequence, r->end))) {
        if (!read_block(j, j->map[position], descriptor)) return false;
        if (get32(descriptor) != MAGIC || get32(descriptor + 8) != sequence) break;
        uint32_t type = get32(descriptor + 4);
        position = after(j, position);
        seen++;
        if (type == TYPE_COMMIT) {
            sequence++;
            continue;
        }
        if (type == TYPE_REVOKE) {
            if (pass == REVOKE && !note_revoked(j, r, descriptor, sequence)) return false;
            continue;
        }
        if (type != TYPE_DESCRIPTOR) break;
        for (uint32_t at = HEADER_BYTES; at + TAG_BYTES <= j->block_size; ) {
            uint32_t block = get32(descriptor + at), flags = get32(descriptor + at + 4);
            at += TAG_BYTES + (flags & TAG_SAME_UUID ? 0 : 16);
            if (pass == REPLAY && !is_revoked(r, block, sequence)) {
                if (!read_block(j, j->map[position], data)) return false;
                if (flags & TAG_ESCAPED) put32(data, MAGIC);
                if (!write_block(j, block, data)) return false;
                r->written++;
            }
            position = after(j, position);
            seen++;
            if (flags & TAG_LAST) break;
        }
    }
    if (pass == SCAN) r->end = sequence;
    return true;
}

bool journal_replay(struct journal *j, uint32_t *blocks) {
    *blocks = 0;
    if (get32(j->super + SB_START) == 0) return true;
    struct replay r = { .revoked = NULL };
    uint8_t *descriptor = kmalloc(j->block_size), *data = kmalloc(j->block_size);
    bool ok = descriptor && data && go_through(j, &r, SCAN, descriptor, data) &&
              go_through(j, &r, REVOKE, descriptor, data) && go_through(j, &r, REPLAY, descriptor, data) &&
              blockdev_flush(j->disk);
    kfree(descriptor);
    kfree(data);
    kfree(r.revoked);
    if (!ok) return false;
    /* Skip a number: the transaction that was cut short has left blocks
       with r.end in the log. */
    j->sequence = r.end + 1;
    j->next = j->first;
    *blocks = r.written;
    return write_super(j, j->sequence, 0) && blockdev_flush(j->disk);
}
