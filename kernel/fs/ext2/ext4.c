#include "ext4.h"
#include "bcache.h"
#include "blockdev.h"
#include "heap.h"
#include "path.h"
#include "print.h"
#include "string.h"

/* ---- What is on the disk --------------------------------------------------
   Little-endian, but for the journal. Only what is read here has a name. */

#define SUPER_BYTES        1024     /* at byte 1024, whatever the block size */
#define SB_BLOCKS          4
#define SB_FREE_BLOCKS     12
#define SB_INODES          0
#define SB_FIRST_BLOCK     20
#define SB_LOG_BLOCK_SIZE  24
#define SB_GROUP_BLOCKS    32
#define SB_GROUP_INODES    40
#define SB_MAGIC           56
#define SB_REVISION        76
#define SB_INODE_SIZE      88
#define SB_COMPAT          92
#define SB_INCOMPAT        96
#define SB_RO_COMPAT       100
#define SB_LABEL           120
#define SB_JOURNAL_INODE   224
#define SB_JOURNAL_DEVICE  228
#define SB_DESC_SIZE       254
#define SB_FIRST_META_BG   260
#define SB_BLOCKS_HIGH     336
#define SB_FREE_HIGH       344

#define EXT_MAGIC          0xEF53
#define ROOT_INODE         2

#define COMPAT_JOURNAL     0x0004
/* What a disk needs us to know before we may read it. */
#define INCOMPAT_FILETYPE  0x0002
#define INCOMPAT_RECOVER   0x0004   /* the journal has changes that are not in their places */
#define INCOMPAT_META_BG   0x0010   /* descriptors lie with their groups */
#define INCOMPAT_EXTENTS   0x0040
#define INCOMPAT_64BIT     0x0080   /* bigger descriptors, for block numbers of 48 bits */
#define INCOMPAT_MMP       0x0100   /* who has it mounted: of no matter to a reader */
#define INCOMPAT_FLEX_BG   0x0200
#define INCOMPAT_EA_INODE  0x0400   /* big extended attributes: we show none */
#define INCOMPAT_CSUM_SEED 0x2000
#define INCOMPAT_LARGEDIR  0x4000
#define INCOMPAT_ENCRYPT   0x10000  /* some directories: those files say so themselves */
#define INCOMPAT_CASEFOLD  0x20000
#define INCOMPAT_KNOWN (INCOMPAT_FILETYPE | INCOMPAT_RECOVER | INCOMPAT_META_BG | INCOMPAT_EXTENTS | \
                        INCOMPAT_64BIT | INCOMPAT_MMP | INCOMPAT_FLEX_BG | INCOMPAT_EA_INODE | \
                        INCOMPAT_CSUM_SEED | INCOMPAT_LARGEDIR | INCOMPAT_ENCRYPT | INCOMPAT_CASEFOLD)
#define EXT2_INCOMPAT      (INCOMPAT_FILETYPE | INCOMPAT_RECOVER)
#define EXT2_RO_COMPAT     0x0003
#define RO_COMPAT_SPARSE   0x0001

/* A group descriptor: where its inodes are. */
#define GD_INODE_TABLE       8
#define GD_INODE_TABLE_HIGH  40     /* if descriptors have 64 bytes */

/* An inode. */
#define INODE_BYTES        128      /* the part that every one has */
#define I_MODE             0
#define I_UID              2
#define I_SIZE             4
#define I_MTIME            16
#define I_GID              24
#define I_LINKS            26
#define I_FLAGS            32
#define I_BLOCK            40       /* 60 bytes: block numbers, or the root of the extent tree */
#define I_BLOCK_BYTES      60
#define I_FILE_ACL         104
#define I_SIZE_HIGH        108
#define I_SECTORS          28
#define I_UID_HIGH         120
#define I_GID_HIGH         122
#define FLAG_ENCRYPTED     0x00000800
#define FLAG_EXTENTS       0x00080000

#define MODE_TYPE          0xF000
#define MODE_DIRECTORY     0x4000
#define MODE_FILE          0x8000
#define MODE_SYMLINK       0xA000

/* The extent tree: a header, then entries of the same size. */
#define EXTENT_MAGIC       0xF30A
#define EXTENT_BYTES       12
#define EXTENT_MAX_DEPTH   5
#define EXTENT_MAX_LENGTH  32768    /* longer: made ready, but never written */

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }
static uint32_t big32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* ---- The driver's state --------------------------------------------------- */

/* A block that the journal has a newer copy of. */
struct newer {
    uint64_t block;                 /* where it belongs */
    uint64_t copy;                  /* where the journal has it; 0: the entry is free */
    uint32_t sequence;              /* the transaction it is from */
    bool escaped;                   /* its first 4 bytes were the journal's magic number */
};

/* One mounted file system. Nothing here changes after ext4_open, so readers
   need no locks. */
struct ext4_fs {
    struct blockdev *disk;
    const struct vfs_ops *ops;
    uint32_t block_size, sectors_per_block;
    uint64_t blocks, free_blocks;
    uint32_t inodes, group_inodes, group_blocks, groups;
    uint32_t first_block;
    uint32_t inode_size, desc_size;
    bool meta_bg, sparse;           /* sparse: only some groups have a copy of the superblock */
    uint32_t first_meta_bg;
    /* What the journal has that is not in its place: a hash table with open
       addressing, whose size is a power of two. NULL: nothing. */
    struct newer *newer;
    uint32_t newer_size, newer_count;
};

static const struct vfs_ops ops_ext2, ops_ext3, ops_ext4;

const struct vfs_ops *ext4_ops_of(const void *instance) {
    return ((const struct ext4_fs *)instance)->ops;
}

/* ---- Blocks ---------------------------------------------------------------- */

static struct newer *newer_slot(const struct ext4_fs *fs, uint64_t block) {
    uint32_t at = (uint32_t)(block * 0x9E3779B97F4A7C15ull >> 32) & (fs->newer_size - 1);
    while (fs->newer[at].copy != 0 && fs->newer[at].block != block) at = (at + 1) & (fs->newer_size - 1);
    return &fs->newer[at];
}

static bool read_home(const struct ext4_fs *fs, uint64_t block, void *buffer) {
    if (block >= fs->blocks) return false;
    return blockdev_read(fs->disk, block * fs->sectors_per_block, fs->sectors_per_block, buffer);
}

/* A block as it is now. */
static bool read_block(const struct ext4_fs *fs, uint64_t block, void *buffer) {
    if (fs->newer_count) {
        const struct newer *n = newer_slot(fs, block);
        if (n->copy != 0) {
            if (!read_home(fs, n->copy, buffer)) return false;
            if (n->escaped) memcpy(buffer, "\xC0\x3B\x39\x98", 4);
            return true;
        }
    }
    return read_home(fs, block, buffer);
}

/* Part of a block. Without a newer copy, only the sectors that are needed. */
static bool read_part(const struct ext4_fs *fs, uint64_t block, uint32_t offset, uint32_t bytes, void *out) {
    if (fs->newer_count && newer_slot(fs, block)->copy != 0) {
        uint8_t *buffer = kmalloc(fs->block_size);
        bool ok = buffer && read_block(fs, block, buffer);
        if (ok) memcpy(out, buffer + offset, bytes);
        kfree(buffer);
        return ok;
    }
    if (block >= fs->blocks) return false;
    uint8_t sector[SECTOR_SIZE];
    for (uint32_t done = 0; done < bytes; ) {
        uint32_t at = offset + done, start = at % SECTOR_SIZE, n = SECTOR_SIZE - start;
        if (n > bytes - done) n = bytes - done;
        if (!blockdev_read(fs->disk, block * fs->sectors_per_block + at / SECTOR_SIZE, 1, sector)) return false;
        memcpy((uint8_t *)out + done, sector + start, n);
        done += n;
    }
    return true;
}

/* ---- Inodes ---------------------------------------------------------------- */

static bool has_super(const struct ext4_fs *fs, uint32_t group) {
    if (!fs->sparse || group <= 1) return true;                        /* else in powers of 3, 5 and 7 */
    for (uint32_t base = 3; base <= 7; base += 2) {
        uint64_t n = base;
        while (n < group) n *= base;
        if (n == group) return true;
    }
    return false;
}

/* Which block has a group's descriptor? */
static uint64_t desc_block(const struct ext4_fs *fs, uint32_t group) {
    uint32_t per_block = fs->block_size / fs->desc_size, index = group / per_block;
    if (!fs->meta_bg || index < fs->first_meta_bg) return (uint64_t)fs->first_block + 1 + index;
    uint32_t first = index * per_block;                 /* the first group of these has it */
    return fs->first_block + (uint64_t)first * fs->group_blocks + (has_super(fs, first) ? 1 : 0);
}

static bool read_inode(const struct ext4_fs *fs, uint64_t number, uint8_t *in) {
    if (number == 0 || number > fs->inodes) return false;
    uint32_t group = (uint32_t)(number - 1) / fs->group_inodes, index = (uint32_t)(number - 1) % fs->group_inodes;
    uint8_t desc[64] = { 0 };
    uint32_t at = group % (fs->block_size / fs->desc_size) * fs->desc_size;
    if (!read_part(fs, desc_block(fs, group), at, fs->desc_size < 64 ? 32 : 64, desc)) return false;
    uint64_t table = get32(desc + GD_INODE_TABLE) | (uint64_t)get32(desc + GD_INODE_TABLE_HIGH) << 32;
    uint64_t byte = (uint64_t)index * fs->inode_size;
    return read_part(fs, table + byte / fs->block_size, (uint32_t)(byte % fs->block_size), INODE_BYTES, in);
}

static uint64_t inode_size(const uint8_t *in) {
    return get32(in + I_SIZE) | (uint64_t)get32(in + I_SIZE_HIGH) << 32;
}

/* ---- Which block of the disk has block `index` of a file? -------------------
   False if that cannot be told: then what is read must be an error, not zeros.
   *block is 0 for a hole. *run (if not NULL) is how many blocks from there on
   follow each other on the disk, or are holes, at least 1. */

static bool extent_block(const struct ext4_fs *fs, const uint8_t *in, uint64_t index, uint64_t *block,
                         uint64_t *run) {
    uint8_t *buffer = NULL;
    const uint8_t *node = in + I_BLOCK;
    uint32_t room = I_BLOCK_BYTES, above = EXTENT_MAX_DEPTH + 1;
    uint64_t next = UINT64_MAX;                         /* where the next extent begins */
    bool ok = false;
    for (;;) {
        uint32_t count = get16(node + 2), depth = get16(node + 6);
        if (get16(node) != EXTENT_MAGIC || depth >= above || (count + 1) * EXTENT_BYTES > room) break;
        above = depth;                                  /* so it ends, whatever the disk says */
        const uint8_t *found = NULL;
        for (uint32_t i = 1; i <= count; i++) {
            const uint8_t *e = node + i * EXTENT_BYTES;
            if (get32(e) > index) {
                if (get32(e) < next) next = get32(e);
                break;
            }
            found = e;
        }
        if (depth == 0) {
            ok = true;
            *block = 0;
            *run = next == UINT64_MAX ? 1 : next - index;
            if (found == NULL) break;
            uint32_t length = get16(found + 4);
            bool unwritten = length > EXTENT_MAX_LENGTH;
            if (unwritten) length -= EXTENT_MAX_LENGTH;
            uint64_t offset = index - get32(found);
            if (offset >= length) break;                /* a hole after it */
            *run = length - offset;
            if (!unwritten) *block = (get32(found + 8) | (uint64_t)get16(found + 6) << 32) + offset;
            if (!unwritten && *block == 0) ok = false;
            break;
        }
        if (found == NULL) {                            /* before the first one */
            ok = true;
            *block = 0;
            *run = next == UINT64_MAX ? 1 : next - index;
            break;
        }
        uint64_t child = get32(found + 4) | (uint64_t)get16(found + 8) << 32;
        if (buffer == NULL) buffer = kmalloc(fs->block_size);
        if (buffer == NULL || !read_block(fs, child, buffer)) break;
        node = buffer;
        room = fs->block_size;
    }
    kfree(buffer);
    return ok;
}

/* The way of ext2 and ext3: 12 numbers, then 1, 2 and 3 levels of blocks full. */
static bool pointer_block(const struct ext4_fs *fs, const uint8_t *in, uint64_t index, uint64_t *block) {
    uint64_t per_block = fs->block_size / 4, span = 1;
    if (index < 12) {
        *block = get32(in + I_BLOCK + 4 * index);
        return true;
    }
    index -= 12;
    int level = 1;
    for (span = per_block; index >= span; span *= per_block) {
        index -= span;
        if (++level > 3) return false;
    }
    *block = get32(in + I_BLOCK + 4 * (11 + level));
    for (span /= per_block; *block != 0; span /= per_block) {
        uint8_t number[4];
        if (!read_part(fs, *block, (uint32_t)(index / span * 4), 4, number)) return false;
        *block = get32(number);
        index %= span;
        if (span == 1) break;
    }
    return true;
}

static bool block_of(const struct ext4_fs *fs, const uint8_t *in, uint64_t index, uint64_t *block, uint64_t *run) {
    if (get32(in + I_FLAGS) & FLAG_EXTENTS) return extent_block(fs, in, index, block, run);
    *run = 1;
    return pointer_block(fs, in, index, block);
}

/* ---- The journal, only read -------------------------------------------------- */

#define JOURNAL_MAGIC      0xC03B3998u
#define TYPE_DESCRIPTOR    1
#define TYPE_COMMIT        2
#define TYPE_SUPER_V1      3
#define TYPE_SUPER_V2      4
#define TYPE_REVOKE        5
#define JS_BLOCK_SIZE      12
#define JS_LENGTH          16
#define JS_FIRST           20
#define JS_SEQUENCE        24
#define JS_START           28
#define JS_INCOMPAT        40
#define JOURNAL_64BIT      0x02
#define JOURNAL_CSUM_V2    0x08
#define JOURNAL_CSUM_V3    0x10
#define JOURNAL_KNOWN      0x3F     /* also: revoke blocks, commits that do not wait, fast commits
                                       (which come after the last whole one: we show that one) */
#define TAG_ESCAPED        0x1
#define TAG_SAME_UUID      0x2
#define TAG_LAST           0x8

struct log {
    struct ext4_fs *fs;
    const uint8_t *inode;
    uint32_t length, first, start, sequence, features;
    uint32_t end;                                       /* the first transaction that is not whole */
    uint8_t *head;                                      /* one block */
};

static bool log_place(const struct log *l, uint32_t position, uint64_t *block) {
    uint64_t run;
    return block_of(l->fs, l->inode, position, block, &run) && *block != 0;
}

static uint32_t log_next(const struct log *l, uint32_t position) {
    return position + 1 < l->length ? position + 1 : l->first;
}

/* Is transaction a before b? The numbers may wrap around. */
static bool before(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) < 0;
}

static bool grow_newer(struct ext4_fs *fs) {
    if (fs->newer && fs->newer_count < fs->newer_size / 2) return true;
    struct newer *old = fs->newer;
    uint32_t old_size = old ? fs->newer_size : 0, size = old ? 2 * old_size : 256;
    struct newer *table = kmalloc(size * sizeof(*table));
    if (table == NULL) return false;
    memset(table, 0, size * sizeof(*table));
    fs->newer = table;
    fs->newer_size = size;
    for (uint32_t i = 0; i < old_size; i++) if (old[i].copy) *newer_slot(fs, old[i].block) = old[i];
    kfree(old);
    return true;
}

/* A revoke block: the older copies of these blocks do not count, because the
   blocks were given to somebody who does not use the journal. Their entry
   points home then, so that a search goes on past it. */
static bool revoke(struct log *l, uint32_t sequence) {
    uint32_t bytes = big32(l->head + 12), wide = l->features & JOURNAL_64BIT ? 8 : 4;
    if (bytes > l->fs->block_size) return false;
    for (uint32_t at = 16; at + wide <= bytes; at += wide) {
        uint64_t block = wide == 8 ? (uint64_t)big32(l->head + at) << 32 | big32(l->head + at + 4) : big32(l->head + at);
        if (block == 0 || block >= l->fs->blocks || !grow_newer(l->fs)) return false;
        struct newer *n = newer_slot(l->fs, block);
        if (n->copy != 0 && before(sequence, n->sequence)) continue;
        if (n->copy == 0) l->fs->newer_count++;
        *n = (struct newer){ .block = block, .copy = block, .sequence = sequence };
    }
    return true;
}

/* Go through the log. The first time only to find how far it is whole, then to
   note what it holds. A transaction's own revoke blocks count for the ones
   before it, wherever in it they are. */
static bool go_through(struct log *l, bool scan) {
    uint32_t position = l->start, sequence = l->sequence, seen = 0;
    uint32_t tag_bytes = l->features & JOURNAL_CSUM_V3 ? 16 :
                         8 + (l->features & JOURNAL_64BIT ? 4 : 0) + (l->features & JOURNAL_CSUM_V2 ? 2 : 0);
    uint32_t tail = l->features & (JOURNAL_CSUM_V2 | JOURNAL_CSUM_V3) ? 4 : 0;
    while (seen < l->length && (scan || before(sequence, l->end))) {
        uint64_t place;
        if (!log_place(l, position, &place) || !read_home(l->fs, place, l->head)) return false;
        if (big32(l->head) != JOURNAL_MAGIC || big32(l->head + 8) != sequence) break;
        uint32_t type = big32(l->head + 4);
        position = log_next(l, position);
        seen++;
        if (type == TYPE_COMMIT) {
            sequence++;
            continue;
        }
        if (type == TYPE_REVOKE) {
            if (!scan && !revoke(l, sequence)) return false;
            continue;
        }
        if (type != TYPE_DESCRIPTOR) break;
        for (uint32_t at = 12; at + tag_bytes + tail <= l->fs->block_size; ) {
            const uint8_t *tag = l->head + at;
            uint64_t block = big32(tag);
            uint32_t flags = big32(tag + 4) & (l->features & JOURNAL_CSUM_V3 ? 0xFFFFFFFF : 0xFFFF);
            if (l->features & JOURNAL_64BIT) block |= (uint64_t)big32(tag + 8) << 32;
            at += tag_bytes + (flags & TAG_SAME_UUID ? 0 : 16);
            if (!scan) {
                if (block >= l->fs->blocks || !log_place(l, position, &place) || !grow_newer(l->fs)) return false;
                struct newer *n = newer_slot(l->fs, block);
                /* (Revoked by this very transaction: it stays as it is.) */
                if (n->copy == 0 || before(n->sequence, sequence) || n->copy != n->block) {
                    if (n->copy == 0) l->fs->newer_count++;
                    *n = (struct newer){ block, place, sequence, (flags & TAG_ESCAPED) != 0 };
                }
            }
            position = log_next(l, position);
            seen++;
            if (flags & TAG_LAST) break;
        }
    }
    if (scan) l->end = sequence;
    return true;
}

/* Note what the journal has that is not in its place. False, and why. */
static bool read_journal(struct ext4_fs *fs, const uint8_t *super, const char **problem) {
    uint8_t inode[INODE_BYTES];
    struct log l = { .fs = fs, .inode = inode, .head = kmalloc(fs->block_size) };
    uint64_t place;
    bool ok = false;
    *problem = "its journal cannot be read";
    if (l.head == NULL) return false;
    if (get32(super + SB_JOURNAL_DEVICE) != 0 || get32(super + SB_JOURNAL_INODE) == 0) {
        *problem = "its journal is on another disk";
    } else if (read_inode(fs, get32(super + SB_JOURNAL_INODE), inode) && log_place(&l, 0, &place) &&
               read_home(fs, place, l.head) && big32(l.head) == JOURNAL_MAGIC) {
        uint32_t type = big32(l.head + 4);
        l.length = big32(l.head + JS_LENGTH);
        l.first = big32(l.head + JS_FIRST);
        l.sequence = big32(l.head + JS_SEQUENCE);
        l.start = big32(l.head + JS_START);
        l.features = type == TYPE_SUPER_V2 ? big32(l.head + JS_INCOMPAT) : 0;
        if (l.features & ~JOURNAL_KNOWN) {
            *problem = "its journal has features we do not know";
        } else if ((type == TYPE_SUPER_V1 || type == TYPE_SUPER_V2) && big32(l.head + JS_BLOCK_SIZE) == fs->block_size &&
                   l.first > 0 && l.first < l.length && l.start < l.length &&
                   l.length <= inode_size(inode) / fs->block_size) {
            ok = l.start == 0 || (go_through(&l, true) && go_through(&l, false));
        }
    }
    kfree(l.head);
    return ok;
}

/* ---- Mounting ------------------------------------------------------------------ */

static void ext4_unmount(void *instance) {
    struct ext4_fs *fs = instance;
    kfree(fs->newer);
    kfree(fs);
}

/* Take in the superblock. A disk can hold any numbers there: NULL if these can
   be worked with, else what is wrong. */
static const char *take_super(struct ext4_fs *fs, const uint8_t *super) {
    uint32_t incompat = get32(super + SB_INCOMPAT), log_size = get32(super + SB_LOG_BLOCK_SIZE);
    if (incompat & ~INCOMPAT_KNOWN) return "it needs features that INOS does not know";
    if (log_size > 2) return "it has blocks bigger than 4 KiB";
    bool wide = incompat & INCOMPAT_64BIT;
    fs->block_size = 1024u << log_size;
    fs->sectors_per_block = fs->block_size / SECTOR_SIZE;
    fs->blocks = get32(super + SB_BLOCKS) | (wide ? (uint64_t)get32(super + SB_BLOCKS_HIGH) << 32 : 0);
    fs->free_blocks = get32(super + SB_FREE_BLOCKS) | (wide ? (uint64_t)get32(super + SB_FREE_HIGH) << 32 : 0);
    fs->inodes = get32(super + SB_INODES);
    fs->group_blocks = get32(super + SB_GROUP_BLOCKS);
    fs->group_inodes = get32(super + SB_GROUP_INODES);
    fs->first_block = get32(super + SB_FIRST_BLOCK);
    fs->inode_size = get32(super + SB_REVISION) == 0 ? INODE_BYTES : get16(super + SB_INODE_SIZE);
    fs->desc_size = wide ? get16(super + SB_DESC_SIZE) : 32;
    fs->meta_bg = incompat & INCOMPAT_META_BG;
    fs->first_meta_bg = get32(super + SB_FIRST_META_BG);
    fs->sparse = get32(super + SB_RO_COMPAT) & RO_COMPAT_SPARSE;
    const char *damaged = "its superblock is damaged";
    if (fs->group_blocks == 0 || fs->group_inodes == 0 || fs->group_inodes > fs->block_size * 8) return damaged;
    if (fs->inode_size < INODE_BYTES || fs->inode_size > fs->block_size || (fs->inode_size & (fs->inode_size - 1))) return damaged;
    if (fs->desc_size < 32 || fs->desc_size > fs->block_size || (fs->desc_size & (fs->desc_size - 1))) return damaged;
    if (wide && fs->desc_size < 64) return damaged;
    if (fs->first_block > 1 || fs->blocks <= fs->first_block) return damaged;
    if (fs->blocks > fs->disk->sectors / fs->sectors_per_block) return "it is bigger than the disk";
    uint64_t groups = (fs->blocks - fs->first_block + fs->group_blocks - 1) / fs->group_blocks;
    if (groups > UINT32_MAX || fs->inodes > groups * fs->group_inodes) return damaged;
    fs->groups = (uint32_t)groups;
    if (fs->free_blocks > fs->blocks) fs->free_blocks = 0;

    bool ext2 = !(incompat & ~EXT2_INCOMPAT) && !(get32(super + SB_RO_COMPAT) & ~EXT2_RO_COMPAT);
    fs->ops = !ext2 ? &ops_ext4 : get32(super + SB_COMPAT) & COMPAT_JOURNAL ? &ops_ext3 : &ops_ext2;
    return NULL;
}

void *ext4_open(struct blockdev *disk) {
    struct ext4_fs *fs = kmalloc(sizeof(*fs));
    uint8_t *super = kmalloc(SUPER_BYTES);
    const char *problem = "it cannot be read";
    if (fs == NULL || super == NULL) goto fail;
    memset(fs, 0, sizeof(*fs));
    fs->disk = disk;
    if (!blockdev_read(disk, 1024 / SECTOR_SIZE, SUPER_BYTES / SECTOR_SIZE, super)) goto fail;
    problem = "it holds no ext file system";
    if (get16(super + SB_MAGIC) != EXT_MAGIC) goto fail;
    problem = take_super(fs, super);
    if (problem) goto fail;
    if (get32(super + SB_INCOMPAT) & INCOMPAT_RECOVER) {
        if (!read_journal(fs, super, &problem)) goto fail;
        kprintf("%s: %s was not cleanly unmounted: %u blocks are read from its journal\n",
                fs->ops->type, disk->name, fs->newer_count);
    }
    uint8_t root[INODE_BYTES];
    problem = "it has no root directory";
    if (!read_inode(fs, ROOT_INODE, root) || (get16(root + I_MODE) & MODE_TYPE) != MODE_DIRECTORY) goto fail;
    kfree(super);
    return fs;

fail:
    kprintf("ext4: %s: %s\n", disk->name, problem);
    if (fs) kfree(fs->newer);
    kfree(fs);
    kfree(super);
    return NULL;
}

/* ---- Directories ----------------------------------------------------------------- */

static bool make_node(const struct ext4_fs *fs, uint64_t number, const char *name, size_t length,
                      struct vfs_node *out) {
    uint8_t in[INODE_BYTES];
    if (!read_inode(fs, number, in)) return false;
    memset(out, 0, sizeof(*out));
    memcpy(out->name, name, name_fits(name, length));
    out->mode = get16(in + I_MODE);
    out->is_directory = (out->mode & MODE_TYPE) == MODE_DIRECTORY;
    out->size = out->is_directory ? 0 : inode_size(in);
    out->uid = get16(in + I_UID) | (uint32_t)get16(in + I_UID_HIGH) << 16;
    out->gid = get16(in + I_GID) | (uint32_t)get16(in + I_GID_HIGH) << 16;
    out->links = get16(in + I_LINKS);
    out->mtime = get32(in + I_MTIME);
    out->id = number;
    out->ops = fs->ops;
    out->fs = (void *)fs;
    return true;
}

/* Call `fn` for each entry but "." and "..", until it returns false. The nodes
   of a directory's hash tree look like unused entries, so they need nothing. */
static void walk(const struct ext4_fs *fs, uint64_t dir,
                 bool (*fn)(uint32_t inode, const char *name, size_t length, void *context), void *context) {
    uint8_t in[INODE_BYTES];
    uint8_t *data = kmalloc(fs->block_size);
    if (data == NULL || !read_inode(fs, dir, in) || (get32(in + I_FLAGS) & FLAG_ENCRYPTED)) goto out;
    uint64_t blocks = inode_size(in) / fs->block_size;
    if (blocks > fs->blocks) goto out;
    for (uint64_t i = 0; i < blocks; i++) {
        uint64_t block, run;
        if (!block_of(fs, in, i, &block, &run) || block == 0 || !read_block(fs, block, data)) break;
        for (uint32_t at = 0; at + 8 <= fs->block_size; ) {
            const uint8_t *e = data + at;
            uint32_t length = get16(e + 4), name = e[6];
            if (length < 8 || (length & 3) || length > fs->block_size - at || name > length - 8) break;
            const char *text = (const char *)e + 8;
            bool dot = text[0] == '.' && (name == 1 || (name == 2 && text[1] == '.'));
            if (get32(e) != 0 && name > 0 && !dot && !fn(get32(e), text, name, context)) goto out;
            at += length;
        }
    }
out:
    kfree(data);
}

struct lookup { const char *name; size_t length; uint32_t found; };

static bool match(uint32_t inode, const char *name, size_t length, void *context) {
    struct lookup *l = context;
    if (!name_is(l->name, l->length, name, length)) return true;
    l->found = inode;
    return false;
}

struct listing { const struct ext4_fs *fs; vfs_visit visit; void *context; };

static bool list_one(uint32_t inode, const char *name, size_t length, void *context) {
    struct listing *l = context;
    struct vfs_node node;
    return !make_node(l->fs, inode, name, length, &node) || l->visit(&node, l->context);
}

/* ---- The VFS operations ------------------------------------------------------------ */

static void ext4_root(void *instance, struct vfs_node *out) {
    const struct ext4_fs *fs = instance;
    if (make_node(fs, ROOT_INODE, "/", 1, out)) return;
    *out = (struct vfs_node){ .name = "/", .is_directory = true, .mode = MODE_DIRECTORY,
                              .id = ROOT_INODE, .ops = fs->ops, .fs = instance };
}

static bool ext4_lookup(const struct vfs_node *dir, const char *name, size_t length, struct vfs_node *out) {
    struct lookup l = { name, length, 0 };
    walk(dir->fs, dir->id, match, &l);
    return l.found != 0 && make_node(dir->fs, l.found, name, length, out);
}

static void ext4_list(const struct vfs_node *dir, vfs_visit visit, void *context) {
    struct listing l = { dir->fs, visit, context };
    walk(dir->fs, dir->id, list_one, &l);
}

static int64_t ext4_read(const struct vfs_node *file, uint64_t offset, void *buffer, uint64_t length) {
    const struct ext4_fs *fs = file->fs;
    uint8_t in[INODE_BYTES], *out = buffer;
    if (!read_inode(fs, file->id, in) || (get32(in + I_FLAGS) & FLAG_ENCRYPTED)) return -1;
    uint64_t size = inode_size(in);
    if (offset >= size) return 0;
    if (length > size - offset) length = size - offset;
    /* A short link's text is in the inode. */
    if ((get16(in + I_MODE) & MODE_TYPE) == MODE_SYMLINK && size < I_BLOCK_BYTES && !(get32(in + I_FLAGS) & FLAG_EXTENTS)) {
        memcpy(buffer, in + I_BLOCK + offset, length);
        return (int64_t)length;
    }
    uint8_t *data = NULL;
    uint64_t done = 0, block = 0, run = 0;
    bool ok = true;
    while (ok && done < length) {
        uint64_t position = offset + done;
        if (run == 0) ok = block_of(fs, in, position / fs->block_size, &block, &run);
        if (!ok) break;
        uint32_t start = (uint32_t)(position % fs->block_size);
        uint64_t chunk = fs->block_size - start;
        if (chunk > length - done) chunk = length - done;
        if (block == 0) {
            memset(out + done, 0, chunk);               /* a hole */
        } else if (chunk == fs->block_size) {
            ok = read_block(fs, block, out + done);
        } else {
            if (data == NULL) data = kmalloc(fs->block_size);
            ok = data && read_block(fs, block, data);
            if (ok) memcpy(out + done, data + start, chunk);
        }
        done += chunk;
        run--;
        if (block != 0) block++;
    }
    kfree(data);
    return ok ? (int64_t)done : -1;
}

/* A page of a file for a program to map, if it is one block of the cache. */
static bool ext4_map_page(const struct vfs_node *file, uint64_t offset, bool shared, struct vfs_page *out) {
    const struct ext4_fs *fs = file->fs;
    uint8_t in[INODE_BYTES];
    uint64_t block, run, start;
    if (shared || fs->block_size != BCACHE_BLOCK_SIZE || !read_inode(fs, file->id, in)) return false;
    uint64_t size = inode_size(in);
    if ((get16(in + I_MODE) & MODE_TYPE) != MODE_FILE || (get32(in + I_FLAGS) & FLAG_ENCRYPTED)) return false;
    if (offset >= size || size - offset < BCACHE_BLOCK_SIZE) return false;
    if (!block_of(fs, in, offset / fs->block_size, &block, &run) || block == 0 || block >= fs->blocks) return false;
    if (fs->newer_count && newer_slot(fs, block)->copy != 0) return false;
    out->disk = blockdev_disk(fs->disk, &start);
    out->lba = start + block * fs->sectors_per_block;
    out->frame = bcache_map(out->disk, out->lba, false, BCACHE_BLOCK_SIZE);
    return out->frame != 0;
}

static bool ext4_usage(void *instance, struct vfs_usage *out) {
    const struct ext4_fs *fs = instance;
    out->block_size = fs->block_size;
    out->blocks = fs->blocks;
    out->free = fs->free_blocks;
    out->read_only = true;
    return true;
}

#define READER(name) {                                                                  \
    .type = name, .root = ext4_root, .lookup = ext4_lookup, .list = ext4_list,          \
    .read = ext4_read, .unmount = ext4_unmount, .usage = ext4_usage,                    \
    .map_page = ext4_map_page, .shared_reads = true,                                    \
}
static const struct vfs_ops ops_ext2 = READER("ext2"), ops_ext3 = READER("ext3"), ops_ext4 = READER("ext4");
