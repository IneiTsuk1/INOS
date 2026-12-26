#include <stdint.h>
#include "ext2.h"
#include "bcache.h"
#include "blockdev.h"
#include "journal.h"
#include "mutex.h"
#include "heap.h"
#include "print.h"
#include "string.h"
#include "rtc.h"

/* ---- What is on the disk ------------------------------------------------ */

#define EXT2_MAGIC  0xEF53
#define ROOT_INODE  2               /* the root directory is always inode 2 */

/* The superblock: the file system's facts and figures. It is always at
   byte 1024 of the disk, whatever the block size. Only the fields we use
   are named; the real one goes on to 1024 bytes. */
struct __attribute__((packed)) superblock {
    uint32_t inodes_count;          /*   0: inodes in the file system     */
    uint32_t blocks_count;          /*   4: blocks in the file system     */
    uint32_t reserved_blocks;       /*   8: kept back for the superuser   */
    uint32_t free_blocks;           /*  12                                */
    uint32_t free_inodes;           /*  16                                */
    uint32_t first_data_block;      /*  20: 1 for 1 KiB blocks, else 0    */
    uint32_t log_block_size;        /*  24: block size = 1024 << this     */
    uint32_t log_frag_size;         /*  28                                */
    uint32_t blocks_per_group;      /*  32                                */
    uint32_t frags_per_group;       /*  36                                */
    uint32_t inodes_per_group;      /*  40                                */
    uint32_t mount_time;            /*  44                                */
    uint32_t write_time;            /*  48                                */
    uint16_t mount_count;           /*  52                                */
    uint16_t max_mount_count;       /*  54                                */
    uint16_t magic;                 /*  56: 0xEF53                        */
    uint16_t state;                 /*  58: 1 = cleanly unmounted         */
    uint16_t errors;                /*  60                                */
    uint16_t minor_rev_level;       /*  62                                */
    uint32_t last_check;            /*  64                                */
    uint32_t check_interval;        /*  68                                */
    uint32_t creator_os;            /*  72                                */
    uint32_t rev_level;             /*  76: 0 = original, 1 = dynamic     */
    uint16_t default_uid;           /*  80                                */
    uint16_t default_gid;           /*  82                                */
    uint32_t first_inode;           /*  84: first inode for normal files  */
    uint16_t inode_size;            /*  88: bytes per inode on the disk   */
    uint16_t block_group_number;    /*  90                                */
    uint32_t feature_compat;        /*  92: safe to ignore                */
    uint32_t feature_incompat;      /*  96: must understand to use at all */
    uint32_t feature_ro_compat;     /* 100: must understand to write      */
    uint8_t  uuid[16];              /* 104                                */
    char     volume_name[16];       /* 120                                */
};

/* One block group descriptor: where a group keeps its bitmaps and inodes. */
struct __attribute__((packed)) group_desc {
    uint32_t block_bitmap;          /* block number of the block bitmap */
    uint32_t inode_bitmap;          /* block number of the inode bitmap */
    uint32_t inode_table;           /* first block of the inode table   */
    uint16_t free_blocks;
    uint16_t free_inodes;
    uint16_t used_dirs;
    uint16_t padding;
    uint8_t  reserved[12];
};
_Static_assert(sizeof(struct group_desc) == 32, "group descriptors are 32 bytes");

/* An inode: everything about a file except its name. */
struct __attribute__((packed)) inode {
    uint16_t mode;                  /* type (top 4 bits) and permissions */
    uint16_t uid;
    uint32_t size;                  /* in bytes (lower 32 bits)          */
    uint32_t atime, ctime, mtime, dtime;
    uint16_t gid;
    uint16_t links_count;           /* how many directory entries name it */
    uint32_t sectors;               /* 512-byte sectors in use, not blocks! */
    uint32_t flags;
    uint32_t osd1;
    uint32_t block[15];             /* 12 direct, then 1, 2, 3 levels of indirect */
    uint32_t generation;
    uint32_t file_acl;
    uint32_t size_high;
    uint32_t fragment_address;
    uint8_t  osd2[12];
};
_Static_assert(sizeof(struct inode) == 128, "the classic inode is 128 bytes");

/* Linux keeps the high 16 bits of the owner and group in osd2. */
#define OSD2_UID_HIGH   4
#define OSD2_GID_HIGH   6

static uint32_t inode_uid(const struct inode *in) {
    return in->uid | (uint32_t)(in->osd2[OSD2_UID_HIGH] | in->osd2[OSD2_UID_HIGH + 1] << 8) << 16;
}

static uint32_t inode_gid(const struct inode *in) {
    return in->gid | (uint32_t)(in->osd2[OSD2_GID_HIGH] | in->osd2[OSD2_GID_HIGH + 1] << 8) << 16;
}

static void set_owner(struct inode *in, uint32_t uid, uint32_t gid) {
    in->uid = (uint16_t)uid;
    in->gid = (uint16_t)gid;
    in->osd2[OSD2_UID_HIGH] = (uint8_t)(uid >> 16);
    in->osd2[OSD2_UID_HIGH + 1] = (uint8_t)(uid >> 24);
    in->osd2[OSD2_GID_HIGH] = (uint8_t)(gid >> 16);
    in->osd2[OSD2_GID_HIGH + 1] = (uint8_t)(gid >> 24);
}

#define MODE_TYPE       0xF000
#define MODE_DIRECTORY  0x4000
#define MODE_FILE       0x8000
#define MODE_SYMLINK    0xA000

/* A symbolic link whose path fits in block[] (60 bytes) keeps it there,
   with no data block at all: a "fast" symlink. Longer paths go in a data
   block like a file's text. A fast link has no sectors in use. */
static bool is_fast_link(const struct inode *in) {
    return (in->mode & MODE_TYPE) == MODE_SYMLINK && in->sectors == 0;
}

/* A directory entry. Entries are packed one after another in the
   directory's blocks; rec_len says where the next one starts. */
struct __attribute__((packed)) dir_entry {
    uint32_t inode;                 /* 0 means "unused"                  */
    uint16_t rec_len;               /* bytes from here to the next entry */
    uint8_t  name_len;
    uint8_t  file_type;             /* 1 file, 2 directory, 7 symlink    */
    char     name[];                /* name_len bytes, no '\0'           */
};

#define INCOMPAT_FILETYPE 0x0002    /* file_type in directory entries    */
#define RO_COMPAT_KNOWN   0x0003    /* sparse superblocks, large files   */
#define INCOMPAT_EXTENTS  0x0040    /* ext4's extents instead of block[] */
#define COMPAT_JOURNAL    0x0004    /* ext3 and ext4 keep a journal      */
#define INCOMPAT_RECOVER  0x0004    /* the journal holds changes to replay */
#define FLAG_INDEX        0x1000    /* inode flag: a directory with a hash tree */

/* Superblock fields that only the journal needs, past struct superblock. */
#define SB_JOURNAL_INODE  224       /* the journal is this inode's data  */
#define SB_JOURNAL_DEVICE 228       /* or on another disk, if not 0      */
#define SB_LAST_ORPHAN    232       /* Linux: inodes it was deleting     */

/* The superblock's state (crash safety, item 40). Linux clears VALID while
   a file system is mounted for writing and sets it again at unmount; we
   clear it at the first change after a sync, and set it again at the
   next sync, so a disk that is left alone for a moment is clean. With a
   journal it stays VALID, and INCOMPAT_RECOVER is what comes and goes. */
#define STATE_VALID       0x0001    /* cleanly unmounted (or synced)     */
#define STATE_ERRORS      0x0002    /* errors were found                 */

/* ---- The driver's state ------------------------------------------------- */

#define POINTER_CACHES 4
#define ALL_FROZEN ((uint8_t *)1)

/* One mounted ext2 file system: everything the driver knows about it. The
   VFS hands it back in every node (vfs_node.fs), so several ext2 disks or
   partitions can be mounted at once. */
struct ext2_fs {
    struct blockdev *disk;
    struct superblock sb;
    uint32_t block_size;            /* 1024, 2048 or 4096                */
    uint32_t sectors_per_block;
    uint32_t group_count;
    uint32_t inode_size;
    struct group_desc *groups;      /* the whole group descriptor table  */
    uint32_t group_table_blocks;
    bool read_only;                 /* true if we must not change the disk */
    bool dirty;                     /* changed since the last sync: the
                                       superblock says "not clean"       */
    bool tables_changed;            /* sb or groups, since they were last written */

    /* Item 87: NULL if the disk has none. */
    struct journal *journal;
    uint8_t *super_block;           /* room for the block with the superblock: a
                                       commit must not need memory */
    /* Blocks given back in the running transaction, one bitmap per group
       (NULL: none). A crash could still bring back the file that had them,
       so nobody gets them before the commit. */
    uint8_t **frozen;               /* or ALL_FROZEN */
    uint32_t frozen_blocks;

    /* Item 85: files are written at the same time. Every change is made
       inside begin_op and end_op, which hold `ops` shared; a commit or sync
       takes it alone, so it never sees half a change. `meta` guards the
       metadata and this struct, and is not held while file data moves.
       Lock order: the VFS's locks, ops, meta, the pointers' locks. */
    struct rwmutex ops;
    struct mutex meta;

    /* The last indirect blocks read (item 39): reading a big file walks the
       same block of pointers hundreds of times in a row. */
    struct pointer_cache {
        struct mutex lock;
        uint32_t block;             /* which block pointers[] holds, or 0 */
        uint32_t *pointers;
    } pointers[POINTER_CACHES];
};

/* File data: straight to the disk (its cache). */
static bool read_data(struct ext2_fs *fs, uint32_t block, void *buffer) {
    if (block >= fs->sb.blocks_count) return false;             /* not on this file system */
    return blockdev_read(fs->disk, (uint64_t)block * fs->sectors_per_block, fs->sectors_per_block, buffer);
}

static bool write_data(struct ext2_fs *fs, uint32_t block, const void *buffer) {
    if (block >= fs->sb.blocks_count) return false;
    return blockdev_write(fs->disk, (uint64_t)block * fs->sectors_per_block, fs->sectors_per_block, buffer);
}

/* The block changed, or is no longer a block of pointers. */
static void forget_pointers(struct ext2_fs *fs, uint32_t block) {
    struct pointer_cache *c = &fs->pointers[block % POINTER_CACHES];
    mutex_lock(&c->lock);
    if (c->block == block) c->block = 0;
    mutex_unlock(&c->lock);
}

/* Metadata: as the running transaction has it, if it does. */
static bool read_block(struct ext2_fs *fs, uint32_t block, void *buffer) {
    if (fs->journal && journal_read(fs->journal, block, 0, fs->block_size, buffer)) return true;
    return read_data(fs, block, buffer);
}

static bool write_block(struct ext2_fs *fs, uint32_t block, const void *buffer) {
    if (block >= fs->sb.blocks_count) return false;
    bool ok = fs->journal ? journal_write(fs->journal, block, buffer) : write_data(fs, block, buffer);
    forget_pointers(fs, block);
    return ok;
}

/* A damaged or hostile disk can hold any numbers in its superblock. The
   code below divides by some of them, sizes buffers with others and indexes
   the group table with the rest, so check them all before using any. */
static const char *superblock_problem(struct ext2_fs *fs) {
    uint32_t size = 1024u << fs->sb.log_block_size;
    uint32_t inode_bytes = fs->sb.rev_level == 0 ? 128 : fs->sb.inode_size;
    if (fs->sb.blocks_per_group == 0 || fs->sb.inodes_per_group == 0) return "a group of size 0";
    if (fs->sb.blocks_per_group > size * 8 || fs->sb.inodes_per_group > size * 8)
        return "a group bigger than its one-block bitmap";
    if (inode_bytes < 128 || inode_bytes > size || (inode_bytes & (inode_bytes - 1)))
        return "a bad inode size";
    if (fs->sb.first_data_block != (size == 1024 ? 1u : 0u)) return "a bad first data block";
    if (fs->sb.blocks_count <= fs->sb.first_data_block) return "no blocks";
    if ((uint64_t)fs->sb.blocks_count * (size / SECTOR_SIZE) > fs->disk->sectors)
        return "more blocks than the disk has";
    uint64_t group_total = (fs->sb.blocks_count - fs->sb.first_data_block + fs->sb.blocks_per_group - 1) /
                      fs->sb.blocks_per_group;
    if (fs->sb.inodes_count == 0 || fs->sb.inodes_count > group_total * fs->sb.inodes_per_group)
        return "more inodes than its groups hold";
    return NULL;
}

static void ext2_free(struct ext2_fs *fs) {
    if (fs == NULL) return;
    journal_close(fs->journal);
    kfree(fs->super_block);
    if (fs->frozen) for (uint32_t g = 0; g < fs->group_count; g++) if (fs->frozen[g] != ALL_FROZEN) kfree(fs->frozen[g]);
    kfree(fs->frozen);
    kfree(fs->groups);
    for (int i = 0; i < POINTER_CACHES; i++) kfree(fs->pointers[i].pointers);
    kfree(fs);
}

static bool check(struct ext2_fs *fs);
static bool ext2_probe(struct ext2_fs *fs);
static bool save_superblock(struct ext2_fs *fs);
static bool save_groups(struct ext2_fs *fs);
static void open_journal(struct ext2_fs *fs, const uint8_t *raw);

void *ext2_open(struct blockdev *disk) {
    struct ext2_fs *fs = kmalloc(sizeof(*fs));
    if (fs == NULL) return NULL;
    memset(fs, 0, sizeof(*fs));
    fs->disk = disk;
    if (!ext2_probe(fs)) {
        ext2_free(fs);
        return NULL;
    }
    return fs;
}

static bool load_groups(struct ext2_fs *fs) {
    for (uint32_t i = 0; i < fs->group_table_blocks; i++) {
        if (!read_block(fs, fs->sb.first_data_block + 1 + i, (uint8_t *)fs->groups + i * fs->block_size)) {
            return false;
        }
    }
    return true;
}

static bool ext2_probe(struct ext2_fs *fs) {
    uint8_t raw[1024];
    if (!blockdev_read(fs->disk, 2, 2, raw)) return false;          /* bytes 1024-2047 */
    memcpy(&fs->sb, raw, sizeof(fs->sb));

    if (fs->sb.magic != EXT2_MAGIC) {
        kprintf("ext2: no ext2 file system on this disk\n");
        return false;
    }
    if (fs->sb.log_block_size > 2) {
        kprintf("ext2: blocks bigger than 4 KiB are not supported\n");
        return false;
    }
    uint32_t unknown = fs->sb.feature_incompat & ~(INCOMPAT_FILETYPE | INCOMPAT_RECOVER);
    if (unknown & INCOMPAT_EXTENTS) {
        kprintf("ext2: this is ext4 (it uses extents). Make the disk with mke2fs -t ext2\n");
        return false;
    }
    if (unknown) {
        kprintf("ext2: the disk needs features we do not know (0x%x)\n", unknown);
        return false;
    }
    fs->read_only = false;
    if (fs->sb.feature_ro_compat & ~RO_COMPAT_KNOWN) {
        kprintf("ext2: unknown read-only features: mounting it read-only\n");
        fs->read_only = true;
    }

    const char *problem = superblock_problem(fs);
    if (problem) {
        kprintf("ext2: the superblock is damaged (%s)\n", problem);
        return false;
    }

    fs->block_size        = 1024 << fs->sb.log_block_size;
    fs->sectors_per_block = fs->block_size / SECTOR_SIZE;
    fs->inode_size        = fs->sb.rev_level == 0 ? 128 : fs->sb.inode_size;
    fs->group_count       = (fs->sb.blocks_count - fs->sb.first_data_block + fs->sb.blocks_per_group - 1)
                        / fs->sb.blocks_per_group;

    /* The group descriptor table starts in the block after the superblock. */
    uint32_t table_bytes  = fs->group_count * sizeof(struct group_desc);
    fs->group_table_blocks = (table_bytes + fs->block_size - 1) / fs->block_size;
    fs->groups = kmalloc(fs->group_table_blocks * fs->block_size);
    fs->frozen = kmalloc(fs->group_count * sizeof(*fs->frozen));
    if (fs->groups == NULL || fs->frozen == NULL) {
        kfree(fs->frozen);
        fs->frozen = NULL;
        return false;
    }
    memset(fs->frozen, 0, fs->group_count * sizeof(*fs->frozen));
    for (int i = 0; i < POINTER_CACHES; i++) {
        fs->pointers[i].pointers = kmalloc(fs->block_size);
        if (fs->pointers[i].pointers == NULL) return false;
    }
    if (!load_groups(fs)) return false;
    if (fs->sb.feature_compat & COMPAT_JOURNAL) open_journal(fs, raw);
    if (fs->sb.magic != EXT2_MAGIC) return false;           /* the disk failed on the way */

    char name[17];
    memcpy(name, fs->sb.volume_name, 16);
    name[16] = '\0';
    kprintf("ext2: volume %s, %u-byte blocks, %u groups, %u of %u inodes free%s\n",
            name[0] ? name : "(no name)", fs->block_size, fs->group_count,
            fs->sb.free_inodes, fs->sb.inodes_count, fs->journal ? ", with a journal" : "");

    /* Crash safety (item 40): was it left in the middle of a change? */
    if (!(fs->sb.state & STATE_VALID) || (fs->sb.state & STATE_ERRORS)) {
        kprintf("ext2: %s was not cleanly unmounted: checking it\n", fs->disk->name);
        if (!check(fs)) {
            kprintf("ext2: the check found damage it cannot fix: mounting read-only\n");
            fs->read_only = true;
        } else if (!fs->read_only) {
            fs->sb.state = STATE_VALID;
            save_superblock(fs);
        }
    }
    if (!fs->read_only) {
        fs->sb.mount_count++;
        fs->sb.mount_time = rtc_now();
        save_superblock(fs);
    }
    return true;
}

/* ---- Inodes and their blocks -------------------------------------------- */

static bool read_inode(struct ext2_fs *fs, uint32_t number, struct inode *out) {
    if (number == 0 || number > fs->sb.inodes_count) return false;
    uint32_t group = (number - 1) / fs->sb.inodes_per_group;   /* inodes count from 1 */
    uint32_t index = (number - 1) % fs->sb.inodes_per_group;
    uint32_t byte  = index * fs->inode_size;                    /* into the inode table */

    uint32_t block = fs->groups[group].inode_table + byte / fs->block_size;
    byte %= fs->block_size;
    if (block >= fs->sb.blocks_count) return false;
    if (fs->journal && journal_read(fs->journal, block, byte, sizeof(*out), out)) return true;
    /* Inodes are 128 bytes or a bigger power of two, so the part we want
       lies in one sector. */
    uint8_t sector[SECTOR_SIZE];
    if (!blockdev_read(fs->disk, (uint64_t)block * fs->sectors_per_block + byte / SECTOR_SIZE, 1, sector)) return false;
    memcpy(out, sector + byte % SECTOR_SIZE, sizeof(*out));
    return true;
}

/* Is this block one of the file system's own: the superblock, the group
   table, a bitmap or part of an inode table? No file may have it. On a disk
   without a journal a crash can leave an indirect block that was never
   written: what it held before, such as a directory with its small inode
   numbers, then passes for block numbers. Such a file must not get the
   bitmap freed, or written over, when it is removed or grows. */
static bool is_own_block(const struct ext2_fs *fs, uint32_t block) {
    if (block < fs->sb.first_data_block || block >= fs->sb.blocks_count) return false;
    if (block <= fs->sb.first_data_block + fs->group_table_blocks) return true;
    const struct group_desc *g = &fs->groups[(block - fs->sb.first_data_block) / fs->sb.blocks_per_group];
    uint32_t inode_blocks = (fs->sb.inodes_per_group * fs->inode_size + fs->block_size - 1) / fs->block_size;
    return block == g->block_bitmap || block == g->inode_bitmap ||
           (block >= g->inode_table && block - g->inode_table < inode_blocks);
}

/* Entry `index` of a block full of block numbers. 0 if `block` is 0, or if
   either is not a block a file can have. */
static uint32_t read_pointer(struct ext2_fs *fs, uint32_t block, uint32_t index) {
    if (block == 0 || index >= fs->block_size / 4 || is_own_block(fs, block)) return 0;
    /* Reading a big file asks the same indirect block for one entry after
       another: keep the last ones (item 39). Readers can run at once, so
       each copy has its own lock. */
    struct pointer_cache *c = &fs->pointers[block % POINTER_CACHES];
    mutex_lock(&c->lock);
    uint32_t result = 0;
    if (c->block == block || read_block(fs, block, c->pointers)) {
        c->block = block;
        result = c->pointers[index];
    } else {
        c->block = 0;
    }
    mutex_unlock(&c->lock);
    return is_own_block(fs, result) ? 0 : result;
}

/* Which disk block holds block `index` of the file? 0 means "none": a
   hole, which reads as zeros. */
static uint32_t block_of(struct ext2_fs *fs, const struct inode *in, uint32_t index) {
    uint32_t per_block = fs->block_size / 4;         /* block numbers per block */
    if (index < 12) {                            /* direct                  */
        return is_own_block(fs, in->block[index]) ? 0 : in->block[index];
    }
    index -= 12;
    if (index < per_block) {                     /* singly indirect         */
        return read_pointer(fs, in->block[12], index);
    }
    index -= per_block;
    if (index < per_block * per_block) {         /* doubly indirect         */
        uint32_t middle = read_pointer(fs, in->block[13], index / per_block);
        return read_pointer(fs, middle, index % per_block);
    }
    return 0;                                    /* triply indirect: not supported */
}

/* Fill in a vfs_node for inode `number`, called `name`. */
static bool make_node(struct ext2_fs *fs, uint32_t number, const char *name, size_t length, struct vfs_node *out) {
    struct inode in;
    if (!read_inode(fs, number, &in)) return false;
    if (length >= VFS_NAME_MAX) length = VFS_NAME_MAX - 1;
    memcpy(out->name, name, length);
    out->name[length] = '\0';
    out->is_directory = (in.mode & MODE_TYPE) == MODE_DIRECTORY;
    out->size = out->is_directory ? 0 : in.size;
    out->mode = in.mode;
    out->uid = inode_uid(&in);
    out->gid = inode_gid(&in);
    out->links = in.links_count;
    out->mtime = in.mtime;
    out->id = number;
    out->ops = &ext2_ops;
    out->fs = fs;
    out->mount = NULL;
    out->hint = 0;
    return true;
}

/* ---- Directories -------------------------------------------------------- */

/* Does the entry at `offset` fit inside the block? A damaged or hostile disk
   could hold any numbers here, so check them before following rec_len. */
static bool entry_ok(struct ext2_fs *fs, const struct dir_entry *e, uint32_t offset) {
    uint32_t left = fs->block_size - offset;
    return left >= 8 && e->rec_len >= 8 && e->rec_len <= left &&
           (e->rec_len & 3) == 0 && e->name_len <= e->rec_len - 8;
}

/* Call `fn` for every used entry in directory `dir`, except "." and "..".
   Stops early if `fn` returns false. */
static void walk_directory(struct ext2_fs *fs, uint32_t dir, bool (*fn)(const struct dir_entry *, void *),
                           void *context) {
    struct inode in;
    if (!read_inode(fs, dir, &in)) return;
    uint8_t *buffer = kmalloc(fs->block_size);
    if (buffer == NULL) return;

    for (uint32_t i = 0; i < (in.size + fs->block_size - 1) / fs->block_size; i++) {
        uint32_t block = block_of(fs, &in, i);
        if (block == 0 || !read_block(fs, block, buffer)) break;
        for (uint32_t offset = 0; offset < fs->block_size; ) {
            struct dir_entry *e = (struct dir_entry *)(buffer + offset);
            if (!entry_ok(fs, e, offset)) break;                 /* damaged: stop */
            bool dot = (e->name_len == 1 && e->name[0] == '.') ||
                       (e->name_len == 2 && e->name[0] == '.' && e->name[1] == '.');
            if (e->inode != 0 && !dot && !fn(e, context)) {
                kfree(buffer);
                return;
            }
            offset += e->rec_len;
        }
    }
    kfree(buffer);
}

struct lookup { const char *name; size_t length; uint32_t found; };

static bool match(const struct dir_entry *e, void *context) {
    struct lookup *l = context;
    if (e->name_len == l->length && memcmp(e->name, l->name, l->length) == 0) {
        l->found = e->inode;
        return false;                                         /* stop */
    }
    return true;
}

struct listing { struct ext2_fs *fs; vfs_visit visit; void *context; };

static bool visit_entry(const struct dir_entry *e, void *context) {
    struct listing *l = context;
    struct vfs_node node;
    if (!make_node(l->fs, e->inode, e->name, e->name_len, &node)) return true;
    return l->visit(&node, l->context);
}

/* ---- Writing: saving the driver's tables --------------------------------- */

/* Write our copy of the superblock back to byte 1024 of the disk. Only the
   fields in struct superblock change; the rest of the 1024 bytes stay. This
   goes past the journal: only while the running transaction is empty. */
static bool save_superblock(struct ext2_fs *fs) {
    uint8_t raw[1024];
    if (!blockdev_read(fs->disk, 2, 2, raw)) return false;
    memcpy(raw, &fs->sb, sizeof(fs->sb));
    return blockdev_write(fs->disk, 2, 2, raw);
}

/* Write the group descriptor table back. */
static bool save_groups(struct ext2_fs *fs) {
    for (uint32_t i = 0; i < fs->group_table_blocks; i++) {
        if (!write_block(fs, fs->sb.first_data_block + 1 + i, (uint8_t *)fs->groups + i * fs->block_size)) {
            return false;
        }
    }
    return true;
}

/* The free counts change with every block, so they are written once, at
   the end of a transaction (or a sync, without a journal: after a crash
   check() counts again). */
static bool save_tables(struct ext2_fs *fs) {
    if (!fs->tables_changed) return true;
    if (fs->journal == NULL) {
        if (!save_groups(fs) || !save_superblock(fs)) return false;
    } else {
        /* The superblock is in block 1, or with bigger blocks, in block 0 at 1024. */
        uint32_t block = fs->sb.first_data_block;
        if (!read_data(fs, block, fs->super_block)) return false;
        memcpy(fs->super_block + 1024 % fs->block_size, &fs->sb, sizeof(fs->sb));
        if (!write_block(fs, block, fs->super_block) || !save_groups(fs)) return false;
    }
    fs->tables_changed = false;
    return true;
}

/* How many blocks save_tables adds to a transaction. */
static uint32_t table_blocks(const struct ext2_fs *fs) {
    return 1 + fs->group_table_blocks;
}

/* Write an inode back to the inode table. With `fresh`, the rest of its
   slot (inodes can be bigger than struct inode) is cleared too. */
static bool write_inode(struct ext2_fs *fs, uint32_t number, const struct inode *in, bool fresh) {
    uint32_t group = (number - 1) / fs->sb.inodes_per_group;
    uint32_t index = (number - 1) % fs->sb.inodes_per_group;
    uint32_t byte  = index * fs->inode_size;
    uint32_t block = fs->groups[group].inode_table + byte / fs->block_size;

    uint8_t *buffer = kmalloc(fs->block_size);
    if (buffer == NULL) return false;
    bool ok = read_block(fs, block, buffer);
    if (ok) {
        if (fresh) memset(buffer + byte % fs->block_size, 0, fs->inode_size);
        memcpy(buffer + byte % fs->block_size, in, sizeof(*in));
        ok = write_block(fs, block, buffer);
    }
    kfree(buffer);
    return ok;
}

/* ---- Writing: allocating blocks and inodes ------------------------------ */

/* Find a 0 bit among the first `count` bits of a bitmap block (that is not
   set in `frozen` either, if there is one), set it, and save the bitmap.
   Returns the bit's number, or -1 if all are taken. */
static int64_t take_bit(struct ext2_fs *fs, uint32_t bitmap_block, uint32_t count, uint32_t start,
                        const uint8_t *frozen) {
    uint8_t *bitmap = kmalloc(fs->block_size);
    if (bitmap == NULL || !read_block(fs, bitmap_block, bitmap)) {
        kfree(bitmap);
        return -1;
    }
    if (start >= count) start = 0;
    int64_t found = -1;
    /* From `start` to the end, then from the beginning. */
    for (uint32_t n = 0; n < count; n++) {
        uint32_t i = start + n < count ? start + n : start + n - count;
        uint8_t taken = bitmap[i / 8] | (frozen ? frozen[i / 8] : 0);
        if (taken == 0xFF && i % 8 == 0 && n + 8 <= count && i + 8 <= count) {
            n += 7;                                 /* a whole byte of taken ones */
            continue;
        }
        if (!(taken & (1 << (i % 8)))) {
            bitmap[i / 8] |= 1 << (i % 8);
            found = write_block(fs, bitmap_block, bitmap) ? (int64_t)i : -1;
            break;
        }
    }
    kfree(bitmap);
    return found;
}

/* Clear bit `bit` of a bitmap block. False if it is not set. */
static bool clear_bit(struct ext2_fs *fs, uint32_t bitmap_block, uint32_t bit) {
    uint8_t *bitmap = kmalloc(fs->block_size);
    if (bitmap == NULL || !read_block(fs, bitmap_block, bitmap)) {
        kfree(bitmap);
        return false;
    }
    bool ok = bitmap[bit / 8] & (1 << (bit % 8));       /* free already: the disk is damaged */
    if (ok) {
        bitmap[bit / 8] &= ~(1 << (bit % 8));
        ok = write_block(fs, bitmap_block, bitmap);
    }
    kfree(bitmap);
    return ok;
}

/* With a journal: nobody may have the block before the commit. */
static void freeze(struct ext2_fs *fs, uint32_t g, uint32_t bit) {
    if (fs->frozen[g] == NULL) {
        fs->frozen[g] = kmalloc(fs->block_size);
        if (fs->frozen[g]) memset(fs->frozen[g], 0, fs->block_size);
        else fs->frozen[g] = ALL_FROZEN;                /* no memory: then none of the group's */
    }
    if (fs->frozen[g] != ALL_FROZEN) fs->frozen[g][bit / 8] |= 1 << (bit % 8);
    fs->frozen_blocks++;
}

/* After the commit. */
static void unfreeze_all(struct ext2_fs *fs) {
    for (uint32_t g = 0; g < fs->group_count && fs->frozen_blocks; g++) {
        if (fs->frozen[g] != ALL_FROZEN) kfree(fs->frozen[g]);
        fs->frozen[g] = NULL;
    }
    fs->frozen_blocks = 0;
}

static void free_block(struct ext2_fs *fs, uint32_t block) {
    if (block < fs->sb.first_data_block || block >= fs->sb.blocks_count) return;   /* 0, or damaged */
    uint32_t g = (block - fs->sb.first_data_block) / fs->sb.blocks_per_group;
    uint32_t bit = (block - fs->sb.first_data_block) % fs->sb.blocks_per_group;
    if (clear_bit(fs, fs->groups[g].block_bitmap, bit)) {
        fs->groups[g].free_blocks++;
        fs->sb.free_blocks++;
        fs->tables_changed = true;
        if (fs->journal) {
            journal_forget(fs->journal, block);
            freeze(fs, g, bit);
        }
        forget_pointers(fs, block);
        uint64_t start, lba = (uint64_t)block * fs->sectors_per_block;
        struct blockdev *whole = blockdev_disk(fs->disk, &start);
        bcache_unmap_blocks(whole, start + lba, fs->sectors_per_block);     /* item 83 */
    }
}

/* Take a free block, preferably `goal` (the one after the file's last
   block, so a growing file stays in one run: item 39), else in group
   `near`. What is in it is the caller's business. Returns its number, or 0
   if the disk is full. */
static uint32_t alloc_block(struct ext2_fs *fs, uint32_t near, uint32_t goal) {
    uint32_t start = 0;
    if (goal > fs->sb.first_data_block && goal < fs->sb.blocks_count) {
        near = (goal - fs->sb.first_data_block) / fs->sb.blocks_per_group;
        start = (goal - fs->sb.first_data_block) % fs->sb.blocks_per_group;
    }
    for (uint32_t n = 0; n < fs->group_count; n++) {
        uint32_t g = (near + n) % fs->group_count;
        if (fs->groups[g].free_blocks == 0 || fs->frozen[g] == ALL_FROZEN) continue;
        /* The last group can be smaller than the others. */
        uint32_t first = fs->sb.first_data_block + g * fs->sb.blocks_per_group;
        uint32_t count = fs->sb.blocks_count - first;
        if (count > fs->sb.blocks_per_group) count = fs->sb.blocks_per_group;

        int64_t bit = take_bit(fs, fs->groups[g].block_bitmap, count, n == 0 ? start : 0, fs->frozen[g]);
        if (bit < 0) continue;
        fs->groups[g].free_blocks--;
        fs->sb.free_blocks--;
        fs->tables_changed = true;
        return first + bit;
    }
    return 0;
}

/* The same for a block of metadata: filled with zeros. */
static uint32_t alloc_zeroed_block(struct ext2_fs *fs, uint32_t near, uint32_t goal) {
    uint8_t *zeros = kmalloc(fs->block_size);
    uint32_t block = zeros ? alloc_block(fs, near, goal) : 0;
    if (block != 0) {
        memset(zeros, 0, fs->block_size);
        if (!write_block(fs, block, zeros)) {
            free_block(fs, block);
            block = 0;
        }
    }
    kfree(zeros);
    return block;
}

/* Take a free inode, preferably in group `near`. 0 if there are none. */
static uint32_t alloc_inode(struct ext2_fs *fs, uint32_t near, bool directory) {
    for (uint32_t n = 0; n < fs->group_count; n++) {
        uint32_t g = (near + n) % fs->group_count;
        if (fs->groups[g].free_inodes == 0) continue;
        int64_t bit = take_bit(fs, fs->groups[g].inode_bitmap, fs->sb.inodes_per_group, 0, NULL);
        if (bit < 0) continue;
        fs->groups[g].free_inodes--;
        if (directory) fs->groups[g].used_dirs++;
        fs->sb.free_inodes--;
        fs->tables_changed = true;
        return g * fs->sb.inodes_per_group + bit + 1;            /* inodes count from 1 */
    }
    return 0;
}

static void free_inode(struct ext2_fs *fs, uint32_t number, bool directory) {
    if (number == 0 || number > fs->sb.inodes_count) return;
    uint32_t g = (number - 1) / fs->sb.inodes_per_group;
    if (clear_bit(fs, fs->groups[g].inode_bitmap, (number - 1) % fs->sb.inodes_per_group)) {
        fs->groups[g].free_inodes++;
        if (directory) fs->groups[g].used_dirs--;
        fs->sb.free_inodes++;
        fs->tables_changed = true;
    }
}

static uint32_t group_of_inode(struct ext2_fs *fs, uint32_t number) {
    return (number - 1) / fs->sb.inodes_per_group;
}

/* ---- Writing: giving a file blocks --------------------------------------- */

/* Set entry `index` of a block full of block numbers. */
static bool write_pointer(struct ext2_fs *fs, uint32_t block, uint32_t index, uint32_t value) {
    if (is_own_block(fs, block)) return false;                  /* the disk is damaged */
    uint32_t *pointers = kmalloc(fs->block_size);
    if (pointers == NULL) return false;
    bool ok = read_block(fs, block, pointers);
    if (ok) {
        pointers[index] = value;
        ok = write_block(fs, block, pointers);
    }
    kfree(pointers);
    return ok;
}

/* Make sure *slot points at a block (an indirect block), allocating one
   if needed. False if the disk is full. */
static bool ensure_block(struct ext2_fs *fs, struct inode *in, uint32_t *slot, uint32_t near) {
    if (*slot != 0) return true;
    *slot = alloc_zeroed_block(fs, near, 0);
    if (*slot == 0) return false;
    in->sectors += fs->sectors_per_block;        /* indirect blocks count as used */
    return true;
}

/* Put `block` in the file at `index`. The blocks of pointers on the way are
   made if needed. False if the disk is full, or the file is too big for
   this driver. */
static bool put_block(struct ext2_fs *fs, struct inode *in, uint32_t index, uint32_t block, uint32_t near) {
    uint32_t per_block = fs->block_size / 4;
    if (index < 12) {
        in->block[index] = block;
        return true;
    }
    index -= 12;
    if (index < per_block) {
        return ensure_block(fs, in, &in->block[12], near) && write_pointer(fs, in->block[12], index, block);
    }
    index -= per_block;
    if (index >= per_block * per_block || !ensure_block(fs, in, &in->block[13], near)) return false;
    uint32_t middle = read_pointer(fs, in->block[13], index / per_block);
    if (middle == 0) {
        if (!ensure_block(fs, in, &middle, near)) return false;
        if (!write_pointer(fs, in->block[13], index / per_block, middle)) {
            free_block(fs, middle);
            in->sectors -= fs->sectors_per_block;
            return false;
        }
    }
    return write_pointer(fs, middle, index % per_block, block);
}

/* Like block_of, but gives the file a new block if it has none there: with
   zeros in it if it is for metadata, else *fresh says that the caller must
   fill it. The caller writes the inode afterwards, also if this fails. 0 if
   the disk is full. */
static uint32_t block_for_write(struct ext2_fs *fs, struct inode *in, uint32_t index, uint32_t near,
                                bool metadata, bool *fresh) {
    uint32_t existing = block_of(fs, in, index);
    if (fresh) *fresh = existing == 0;
    if (existing != 0) return existing;

    /* Right after the file's previous block, if that one is free. */
    uint32_t previous = index > 0 ? block_of(fs, in, index - 1) : 0;
    uint32_t goal = previous ? previous + 1 : 0;
    uint32_t block = metadata ? alloc_zeroed_block(fs, near, goal) : alloc_block(fs, near, goal);
    if (block == 0) return 0;
    if (!put_block(fs, in, index, block, near)) {
        free_block(fs, block);
        return 0;
    }
    in->sectors += fs->sectors_per_block;
    return block;
}

/* Free every block in a block of block numbers, `depth` levels deep, and
   then the block itself. */
static void free_tree(struct ext2_fs *fs, uint32_t block, int depth) {
    if (block == 0 || is_own_block(fs, block)) return;
    if (depth > 0) {
        uint32_t *pointers = kmalloc(fs->block_size);
        if (pointers != NULL && read_block(fs, block, pointers)) {
            for (uint32_t i = 0; i < fs->block_size / 4; i++) free_tree(fs, pointers[i], depth - 1);
        }
        kfree(pointers);
    }
    free_block(fs, block);
}

/* Give back all of a file's blocks. The caller writes the inode. */
static void free_all_blocks(struct ext2_fs *fs, struct inode *in) {
    if (is_fast_link(in)) {                   /* block[] holds text, not block numbers */
        memset(in->block, 0, sizeof(in->block));
        in->size = 0;
        return;
    }
    for (int i = 0; i < 12; i++) free_tree(fs, in->block[i], 0);
    free_tree(fs, in->block[12], 1);
    free_tree(fs, in->block[13], 2);
    free_tree(fs, in->block[14], 3);
    memset(in->block, 0, sizeof(in->block));
    in->sectors = 0;
    in->size = 0;
}

/* ---- Writing: directory entries ------------------------------------------ */

/* The space an entry with a name of `length` bytes needs: 8 bytes, then the
   name, rounded up to a multiple of 4. */
static uint32_t entry_size(uint32_t length) {
    return (8 + length + 3) & ~3u;
}

/* The file_type byte of a directory entry, from the inode's mode. */
static uint8_t file_type_for(struct ext2_fs *fs, uint16_t mode) {
    if (!(fs->sb.feature_incompat & INCOMPAT_FILETYPE)) return 0;
    if ((mode & MODE_TYPE) == MODE_DIRECTORY) return 2;
    if ((mode & MODE_TYPE) == MODE_SYMLINK) return 7;
    return 1;                                    /* a regular file */
}

/* Put an entry for inode `number` in directory `dir`. */
static bool add_entry(struct ext2_fs *fs, uint32_t dir, const char *name, size_t length, uint32_t number,
                      uint16_t mode) {
    struct inode in;
    if (!read_inode(fs, dir, &in)) return false;
    uint32_t needed = entry_size(length);
    uint8_t *buffer = kmalloc(fs->block_size);
    if (buffer == NULL) return false;

    /* ext3 may keep a hash tree in what looks like unused space. We search
       a directory from start to end, and do not look after its tree: say
       that it no longer has one, as Linux's ext2 does. */
    if (in.flags & FLAG_INDEX) {
        in.flags &= ~FLAG_INDEX;
        if (!write_inode(fs, dir, &in, false)) {
            kfree(buffer);
            return false;
        }
    }

    /* Look for an entry with enough room after it, or an unused one. */
    uint32_t blocks = in.size / fs->block_size;
    for (uint32_t i = 0; i < blocks; i++) {
        uint32_t block = block_of(fs, &in, i);
        if (block == 0 || !read_block(fs, block, buffer)) break;
        for (uint32_t offset = 0; offset < fs->block_size; ) {
            struct dir_entry *e = (struct dir_entry *)(buffer + offset);
            if (!entry_ok(fs, e, offset)) break;
            uint32_t used = e->inode ? entry_size(e->name_len) : 0;
            if (e->rec_len - used >= needed) {
                struct dir_entry *fresh = e;
                if (used > 0) {                     /* split: e keeps what it uses */
                    fresh = (struct dir_entry *)(buffer + offset + used);
                    fresh->rec_len = e->rec_len - used;
                    e->rec_len = used;
                }
                fresh->inode = number;
                fresh->name_len = length;
                fresh->file_type = file_type_for(fs, mode);
                memcpy(fresh->name, name, length);
                bool ok = write_block(fs, block, buffer);
                kfree(buffer);
                return ok;
            }
            offset += e->rec_len;
        }
    }

    /* No room: give the directory one more block, holding just this entry. */
    uint32_t block = block_for_write(fs, &in, blocks, group_of_inode(fs, dir), true, NULL);
    if (block == 0) {
        kfree(buffer);
        return false;
    }
    memset(buffer, 0, fs->block_size);
    struct dir_entry *e = (struct dir_entry *)buffer;
    e->inode = number;
    e->rec_len = fs->block_size;                        /* the whole block */
    e->name_len = length;
    e->file_type = file_type_for(fs, mode);
    memcpy(e->name, name, length);
    in.size += fs->block_size;
    bool ok = write_block(fs, block, buffer) && write_inode(fs, dir, &in, false);
    kfree(buffer);
    return ok;
}

/* Take the entry called `name` out of directory `dir`. Returns its inode
   number, or 0 if there is none. */
static uint32_t remove_entry(struct ext2_fs *fs, uint32_t dir, const char *name, size_t length) {
    struct inode in;
    if (!read_inode(fs, dir, &in)) return 0;
    uint8_t *buffer = kmalloc(fs->block_size);
    if (buffer == NULL) return 0;

    for (uint32_t i = 0; i < in.size / fs->block_size; i++) {
        uint32_t block = block_of(fs, &in, i);
        if (block == 0 || !read_block(fs, block, buffer)) break;
        struct dir_entry *previous = NULL;
        for (uint32_t offset = 0; offset < fs->block_size; ) {
            struct dir_entry *e = (struct dir_entry *)(buffer + offset);
            if (!entry_ok(fs, e, offset)) break;
            if (e->inode != 0 && e->name_len == length && memcmp(e->name, name, length) == 0) {
                uint32_t number = e->inode;
                /* The entry before takes over its space. The first entry in a
                   block has none before it, so it is just marked unused. */
                if (previous) previous->rec_len += e->rec_len;
                else e->inode = 0;
                bool ok = write_block(fs, block, buffer);
                kfree(buffer);
                return ok ? number : 0;
            }
            previous = e;
            offset += e->rec_len;
        }
    }
    kfree(buffer);
    return 0;
}

static bool found_any(const struct dir_entry *e, void *context) {
    (void)e;
    *(bool *)context = true;
    return false;                                   /* one is enough */
}

/* ---- Crash safety (items 40 and 87) -------------------------------------- */

/* With a journal, the blocks of metadata that one operation changes at most
   are promised to it beforehand (begin_op), so that a transaction always has
   room for whole operations. Every operation but freeing a file stays
   within OP_BLOCKS: a write takes at most WRITE_BLOCKS data blocks, so as
   many bitmaps, plus the inode and a few blocks of pointers. */
#define WRITE_BLOCKS 32
#define OP_BLOCKS    48

/* Freeing a file changes at most every group's bitmap, the inode, and
   (removing it) its directory; its blocks of pointers are just dropped. */
static uint32_t free_op_blocks(const struct ext2_fs *fs) {
    return fs->group_count + 16 > OP_BLOCKS ? fs->group_count + 16 : OP_BLOCKS;
}

/* Before the first change after a sync: say on the disk that the file
   system is in the middle of changes. If we crash before the next sync,
   the next boot sees it, and replays the journal or checks the disk. */
static bool begin_change(struct ext2_fs *fs) {
    if (fs->read_only || fs->disk->read_only) return false;
    if (!fs->dirty) {
        if (fs->journal) fs->sb.feature_incompat |= INCOMPAT_RECOVER;
        else fs->sb.state &= ~STATE_VALID;
        if (!save_superblock(fs) || !blockdev_flush(fs->disk)) return false;
        fs->dirty = true;
    }
    return true;
}

/* Make every finished operation durable. Nobody is in the middle of one: we
   have fs->ops alone. */
static bool commit(struct ext2_fs *fs) {
    if (!save_tables(fs) || (fs->journal && !journal_commit(fs->journal))) {
        if (!blockdev_gone(fs->disk)) {
            kprintf_error("ext2: %s: cannot write: read-only from now on\n", fs->disk->name);
        }
        fs->read_only = true;
        return false;
    }
    unfreeze_all(fs);
    return true;
}

/* Begin a change of up to `blocks` blocks of metadata. False if the file
   system cannot be changed; else end_op must follow. Operations never
   nest: a commit may be waiting for this one to end. */
static bool begin_op(struct ext2_fs *fs, uint32_t blocks) {
    for (;;) {
        rwmutex_read_lock(&fs->ops);
        mutex_lock(&fs->meta);
        bool ok = begin_change(fs);
        bool full = false;
        if (ok && fs->journal) {
            /* Is there room in the transaction, and on the disk besides what
               only the commit gives back? */
            full = fs->frozen_blocks && fs->sb.free_blocks < fs->frozen_blocks + 2 * OP_BLOCKS;
            if (!full) {
                enum journal_room room = journal_reserve(fs->journal, blocks);
                full = room == JOURNAL_FULL;
                ok = room != JOURNAL_NO_MEMORY;
            }
        }
        mutex_unlock(&fs->meta);
        if (ok && !full) return true;
        rwmutex_read_unlock(&fs->ops);
        if (!ok) return false;
        rwmutex_write_lock(&fs->ops);
        ok = commit(fs);
        rwmutex_write_unlock(&fs->ops);
        if (!ok) return false;
    }
}

static void end_op(struct ext2_fs *fs, uint32_t blocks) {
    if (fs->journal) {
        mutex_lock(&fs->meta);
        journal_unreserve(fs->journal, blocks);
        mutex_unlock(&fs->meta);
    }
    rwmutex_read_unlock(&fs->ops);
}

static bool ext2_sync(void *instance);

/* Is anything waiting that a crash would lose? Then with a journal,
   committing it is enough: marking the disk clean as well can wait until
   nothing happens for a while. */
static bool ext2_commit(void *instance) {
    struct ext2_fs *fs = instance;
    if (fs->read_only || !fs->dirty) return true;
    if (fs->journal == NULL || (journal_used(fs->journal) == 0 && !fs->tables_changed)) return ext2_sync(fs);
    /* Most of the waiting for the disk happens here, with nobody kept out. */
    if (!blockdev_flush(fs->disk)) return false;
    rwmutex_write_lock(&fs->ops);
    bool ok = commit(fs);
    rwmutex_write_unlock(&fs->ops);
    return ok;
}

static bool ext2_sync(void *instance) {
    struct ext2_fs *fs = instance;
    if (fs->read_only || !fs->dirty) return true;
    if (!blockdev_flush(fs->disk)) return false;
    rwmutex_write_lock(&fs->ops);
    /* Everything else first, then the mark that says it is all there. */
    bool ok = commit(fs) && (fs->journal ? journal_finish(fs->journal) : blockdev_flush(fs->disk));
    if (ok) {
        if (fs->journal) fs->sb.feature_incompat &= ~INCOMPAT_RECOVER;
        else fs->sb.state |= STATE_VALID;
        fs->sb.write_time = rtc_now();
        ok = save_superblock(fs) && blockdev_flush(fs->disk);
        if (ok) fs->dirty = false;
        else if (fs->journal) fs->sb.feature_incompat |= INCOMPAT_RECOVER;
        else fs->sb.state &= ~STATE_VALID;
    }
    rwmutex_write_unlock(&fs->ops);
    return ok;
}

static void ext2_unmount(void *instance) {
    ext2_sync(instance);
    ext2_free(instance);
}

/* Read the superblock and the groups again: the journal had newer ones. */
static bool reload(struct ext2_fs *fs) {
    uint8_t raw[1024];
    struct superblock sb;
    if (!blockdev_read(fs->disk, 2, 2, raw)) return false;
    memcpy(&sb, raw, sizeof(sb));
    /* What we worked out from the old one must still hold. */
    if (sb.magic != EXT2_MAGIC || sb.blocks_count != fs->sb.blocks_count ||
        sb.inodes_count != fs->sb.inodes_count || sb.log_block_size != fs->sb.log_block_size ||
        sb.blocks_per_group != fs->sb.blocks_per_group || sb.inodes_per_group != fs->sb.inodes_per_group ||
        sb.first_data_block != fs->sb.first_data_block || sb.inode_size != fs->sb.inode_size) return false;
    fs->sb = sb;
    return load_groups(fs);
}

/* Find the journal, and replay it if the disk was not cleanly unmounted.
   Whatever goes wrong, the disk can still be read. */
static void open_journal(struct ext2_fs *fs, const uint8_t *raw) {
    uint32_t number, device, orphan;
    memcpy(&number, raw + SB_JOURNAL_INODE, 4);
    memcpy(&device, raw + SB_JOURNAL_DEVICE, 4);
    memcpy(&orphan, raw + SB_LAST_ORPHAN, 4);
    const char *problem = NULL;
    struct inode in;
    uint32_t *map = NULL, length = 0;
    if (device != 0 || number == 0) problem = "its journal is on another disk";
    else if (fs->disk->read_only) problem = "the disk is read-only";
    else if (!read_inode(fs, number, &in) || (in.mode & MODE_TYPE) != MODE_FILE) problem = "its journal is damaged";
    if (problem == NULL) {
        length = in.size / fs->block_size;
        map = length ? kmalloc(length * sizeof(*map)) : NULL;
        if (map == NULL) problem = "no memory for its journal";
    }
    if (problem == NULL) {
        for (uint32_t i = 0; i < length; i++) map[i] = block_of(fs, &in, i);
        fs->journal = journal_open(fs->disk, fs->block_size, fs->sb.blocks_count, map, length, &problem);
    }
    bool recover = fs->sb.feature_incompat & INCOMPAT_RECOVER;
    if (fs->journal && recover && !fs->read_only) {
        uint32_t blocks;
        if (!journal_replay(fs->journal, &blocks) || !reload(fs)) {
            problem = "its journal cannot be replayed";
        } else {
            kprintf("ext2: %s was not cleanly unmounted: %u blocks restored from its journal\n",
                    fs->disk->name, blocks);
            fs->sb.feature_incompat &= ~INCOMPAT_RECOVER;
            if (!save_superblock(fs) || !blockdev_flush(fs->disk)) problem = "the disk failed";
        }
        for (int i = 0; i < POINTER_CACHES; i++) fs->pointers[i].block = 0;
    } else if (recover) {
        kprintf("ext2: %s was not cleanly unmounted: its last changes may be missing\n", fs->disk->name);
    }
    if (fs->journal && journal_capacity(fs->journal) < 2 * (free_op_blocks(fs) + table_blocks(fs))) {
        problem = "its journal is too small";
    }
    if (orphan != 0) problem = "Linux was deleting files on it: run e2fsck";
    if (problem) {
        kprintf("ext2: %s: mounting it read-only: %s\n", fs->disk->name, problem);
        fs->read_only = true;
    }
    if (fs->read_only) {
        journal_close(fs->journal);
        fs->journal = NULL;
        return;
    }
    /* save_tables always has room, and its memory: a commit that failed for
       want of a page would make the disk read-only for good. */
    fs->super_block = kmalloc(fs->block_size);
    if (fs->super_block == NULL || journal_reserve(fs->journal, table_blocks(fs)) != JOURNAL_OK) fs->read_only = true;
}

/* Count the 0 bits among the first `count` of a bitmap block. -1 if it
   cannot be read. */
static int64_t count_free(struct ext2_fs *fs, uint32_t bitmap_block, uint32_t count, uint8_t *bitmap) {
    if (!read_block(fs, bitmap_block, bitmap)) return -1;
    int64_t free = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (!(bitmap[i / 8] & (1 << (i % 8)))) free++;
    }
    return free;
}

/* The check at boot after a crash. A crash in the middle of a change
   most often leaves the free counts (in the group table and superblock)
   out of step with the bitmaps, because they are written one after the
   other: count the bitmaps again and fix the counts. Then make sure the
   root directory is still a directory. A disk with a journal needs this
   only if something else went wrong. False if the disk is too damaged
   to use for writing. A full check (lost blocks, orphan inodes) is
   e2fsck's job. */
static bool check(struct ext2_fs *fs) {
    uint8_t *bitmap = kmalloc(fs->block_size);
    if (bitmap == NULL) return false;
    uint32_t fixed = 0;
    uint64_t free_blocks = 0, free_inodes = 0;
    bool ok = true;
    for (uint32_t g = 0; g < fs->group_count && ok; g++) {
        uint32_t first = fs->sb.first_data_block + g * fs->sb.blocks_per_group;
        uint32_t count = fs->sb.blocks_count - first;
        if (count > fs->sb.blocks_per_group) count = fs->sb.blocks_per_group;
        int64_t blocks = count_free(fs, fs->groups[g].block_bitmap, count, bitmap);
        int64_t inodes = count_free(fs, fs->groups[g].inode_bitmap, fs->sb.inodes_per_group, bitmap);
        if (blocks < 0 || inodes < 0) {
            kprintf("ext2: check: cannot read the bitmaps of group %u\n", g);
            ok = false;
            break;
        }
        if (fs->groups[g].free_blocks != blocks || fs->groups[g].free_inodes != inodes) {
            kprintf("ext2: check: group %u said %u blocks and %u inodes free, the bitmaps say %ld and %ld\n",
                    g, fs->groups[g].free_blocks, fs->groups[g].free_inodes, blocks, inodes);
            fs->groups[g].free_blocks = (uint16_t)blocks;
            fs->groups[g].free_inodes = (uint16_t)inodes;
            fixed++;
        }
        free_blocks += blocks;
        free_inodes += inodes;
    }
    kfree(bitmap);
    if (!ok) return false;
    if (fs->sb.free_blocks != free_blocks || fs->sb.free_inodes != free_inodes) {
        kprintf("ext2: check: the superblock said %u blocks and %u inodes free, the bitmaps say %lu and %lu\n",
                fs->sb.free_blocks, fs->sb.free_inodes, free_blocks, free_inodes);
        fs->sb.free_blocks = (uint32_t)free_blocks;
        fs->sb.free_inodes = (uint32_t)free_inodes;
        fixed++;
    }
    struct inode root;
    if (!read_inode(fs, ROOT_INODE, &root) || (root.mode & MODE_TYPE) != MODE_DIRECTORY) {
        kprintf("ext2: check: the root directory is damaged\n");
        return false;
    }
    if (fixed && !fs->read_only) {
        /* Nothing has begun yet, so this need not go through the journal. */
        struct journal *journal = fs->journal;
        fs->journal = NULL;
        fs->tables_changed = true;
        ok = save_tables(fs);
        fs->journal = journal;
        if (!ok) return false;
    }
    kprintf("ext2: check: done, %u count%s fixed\n", fixed, fixed == 1 ? "" : "s");
    return true;
}

/* ---- The VFS operations ------------------------------------------------- */

static void ext2_root(void *instance, struct vfs_node *out) {
    struct ext2_fs *fs = instance;
    if (!make_node(fs, ROOT_INODE, "/", 1, out)) {
        *out = (struct vfs_node){ .name = "/", .is_directory = true,
                                  .id = ROOT_INODE, .ops = &ext2_ops, .fs = fs };
    }
}

static bool ext2_lookup(const struct vfs_node *dir, const char *name, size_t length,
                        struct vfs_node *out) {
    struct ext2_fs *fs = dir->fs;
    struct lookup l = { name, length, 0 };
    walk_directory(fs, dir->id, match, &l);       /* ext2 names are case-sensitive */
    return l.found != 0 && make_node(fs, l.found, name, length, out);
}

static void ext2_list(const struct vfs_node *dir, vfs_visit visit, void *context) {
    struct ext2_fs *fs = dir->fs;
    struct listing l = { fs, visit, context };
    walk_directory(fs, dir->id, visit_entry, &l);
}

static int64_t ext2_read(const struct vfs_node *file, uint64_t offset,
                         void *buffer, uint64_t length) {
    struct ext2_fs *fs = file->fs;
    struct inode in;
    if (!read_inode(fs, file->id, &in)) return -1;
    if (is_fast_link(&in)) {                         /* the text is in block[] */
        if (offset >= in.size) return 0;
        if (length > in.size - offset) length = in.size - offset;
        memcpy(buffer, (uint8_t *)in.block + offset, length);
        return length;
    }
    bool metadata = (in.mode & MODE_TYPE) != MODE_FILE;     /* a long link's text */
    uint8_t *block_data = kmalloc(fs->block_size);
    if (block_data == NULL) return -1;

    uint8_t *out = buffer;
    uint64_t done = 0;
    bool ok = true;
    while (done < length && ok) {
        uint64_t position = offset + done;
        uint32_t block = block_of(fs, &in, position / fs->block_size);
        uint64_t start = position % fs->block_size;
        uint64_t chunk = fs->block_size - start;
        if (chunk > length - done) chunk = length - done;
        if (block == 0) {
            memset(out + done, 0, chunk);                           /* a hole */
        } else if (chunk == fs->block_size && !metadata) {
            ok = read_data(fs, block, out + done);
        } else {
            ok = metadata ? read_block(fs, block, block_data) : read_data(fs, block, block_data);
            if (ok) memcpy(out + done, block_data + start, chunk);
        }
        done += chunk;
    }
    kfree(block_data);
    return ok ? (int64_t)done : -1;
}

/* The operations below that change names have the whole mount to themselves,
   so they need no fs->meta. If one fails halfway, what it did stays in the
   transaction: each puts right what it had begun. */

/* Give back an inode that got no name after all, and its blocks. */
static void drop_inode(struct ext2_fs *fs, uint32_t number, struct inode *in) {
    bool directory = (in->mode & MODE_TYPE) == MODE_DIRECTORY;
    free_all_blocks(fs, in);
    free_inode(fs, number, directory);
    memset(in, 0, sizeof(*in));
    write_inode(fs, number, in, false);
}

/* Add `change` to the link count of inode `number`. */
static bool adjust_links(struct ext2_fs *fs, uint32_t number, int change) {
    struct inode in;
    if (!read_inode(fs, number, &in)) return false;
    in.links_count = (uint16_t)(in.links_count + change);
    return write_inode(fs, number, &in, false);
}

/* The first block of a new directory: "." (itself) and ".." (its parent). */
static bool fill_directory(struct ext2_fs *fs, struct inode *in, uint32_t number, uint32_t parent) {
    uint32_t block = block_for_write(fs, in, 0, group_of_inode(fs, parent), true, NULL);
    uint8_t *buffer = block ? kmalloc(fs->block_size) : NULL;
    if (buffer == NULL) return false;
    memset(buffer, 0, fs->block_size);
    struct dir_entry *dot = (struct dir_entry *)buffer;
    dot->inode = number;
    dot->rec_len = 12;
    dot->name_len = 1;
    dot->file_type = file_type_for(fs, MODE_DIRECTORY);
    dot->name[0] = '.';
    struct dir_entry *dotdot = (struct dir_entry *)(buffer + 12);
    dotdot->inode = parent;
    dotdot->rec_len = fs->block_size - 12;          /* the rest of the block */
    dotdot->name_len = 2;
    dotdot->file_type = file_type_for(fs, MODE_DIRECTORY);
    dotdot->name[0] = '.';
    dotdot->name[1] = '.';
    bool ok = write_block(fs, block, buffer);
    kfree(buffer);
    in->size = fs->block_size;
    return ok;
}

static bool create(struct ext2_fs *fs, uint32_t dir, const char *name, size_t length,
                   bool directory, struct vfs_node *out) {
    /* Near its directory. */
    uint32_t number = alloc_inode(fs, group_of_inode(fs, dir), directory);
    if (number == 0) return false;

    struct inode in;
    memset(&in, 0, sizeof(in));
    in.atime = in.ctime = in.mtime = rtc_now();     /* made just now */
    in.mode = directory ? MODE_DIRECTORY | 0755 : MODE_FILE | 0644;     /* rwxr-xr-x, rw-r--r-- */
    in.links_count = directory ? 2 : 1;             /* its entry, and a directory's own "." */
    if ((directory && !fill_directory(fs, &in, number, dir)) || !write_inode(fs, number, &in, true) ||
        !add_entry(fs, dir, name, length, number, in.mode)) {
        drop_inode(fs, number, &in);
        return false;
    }
    /* The new ".." names the parent, so the parent has one more link. */
    if (directory && !adjust_links(fs, dir, +1)) return false;
    return make_node(fs, number, name, length, out);
}

static bool ext2_create(const struct vfs_node *dir, const char *name, size_t length,
                        bool directory, struct vfs_node *out) {
    struct ext2_fs *fs = dir->fs;
    if (length > 255) return false;
    for (size_t i = 0; i < length; i++) if (name[i] == '/') return false;
    if (!begin_op(fs, OP_BLOCKS)) return false;
    bool ok = create(fs, (uint32_t)dir->id, name, length, directory, out);
    end_op(fs, OP_BLOCKS);
    return ok;
}

/* Write up to WRITE_BLOCKS blocks of a file, as one operation. First the
   file gets the blocks it lacks, then the data goes to them, and last the
   inode says so: the commit makes the data durable before the inode. Nothing
   else reads or changes this file meanwhile (ext2_file_key), but others may
   be written: fs->meta. *offset may be VFS_APPEND. Returns the bytes
   written, or -1. */
static int64_t write_piece(struct ext2_fs *fs, struct vfs_node *file, uint64_t *offset,
                           const uint8_t *data, uint64_t length, uint8_t *block_data) {
    uint32_t blocks[WRITE_BLOCKS + 1], number = (uint32_t)file->id, count = 0;
    bool fresh[WRITE_BLOCKS + 1];
    struct inode in;
    if (!begin_op(fs, OP_BLOCKS)) return -1;
    mutex_lock(&fs->meta);
    bool ok = read_inode(fs, number, &in) && in.links_count != 0;   /* 0: it was removed */
    if (ok && *offset == VFS_APPEND) *offset = in.size;
    ok = ok && *offset <= 0xFFFFFFFFull && length <= 0xFFFFFFFFull - *offset;   /* we only keep 32-bit sizes */
    uint32_t first = (uint32_t)(*offset / fs->block_size), start = (uint32_t)(*offset % fs->block_size);
    uint64_t room = WRITE_BLOCKS * (uint64_t)fs->block_size - start;
    if (length > room) length = room;
    if (ok && length > 0) {
        uint32_t wanted = (uint32_t)((start + length - 1) / fs->block_size) + 1;
        for (; count < wanted; count++) {
            blocks[count] = block_for_write(fs, &in, first + count, group_of_inode(fs, number), false, &fresh[count]);
            if (blocks[count] == 0) break;                      /* disk full */
        }
    }
    mutex_unlock(&fs->meta);

    uint64_t done = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t from = i == 0 ? start : 0;
        uint64_t chunk = fs->block_size - from;
        if (chunk > length - done) chunk = length - done;
        bool written = true;
        if (chunk == fs->block_size) {
            written = write_data(fs, blocks[i], data + done);   /* straight from the caller */
        } else {
            /* Changing part of a block: keep the rest. */
            if (fresh[i]) memset(block_data, 0, fs->block_size);
            else written = read_data(fs, blocks[i], block_data);
            if (written) {
                memcpy(block_data + from, data + done, chunk);
                written = write_data(fs, blocks[i], block_data);
            }
        }
        if (!written) break;
        done += chunk;
    }

    if (ok) {
        if (*offset + done > in.size && done > 0) in.size = (uint32_t)(*offset + done);
        in.mtime = in.ctime = rtc_now();             /* even a 0-byte write (touch) */
        mutex_lock(&fs->meta);
        ok = write_inode(fs, number, &in, false);
        mutex_unlock(&fs->meta);
    }
    end_op(fs, OP_BLOCKS);
    if (!ok) return -1;
    file->size = in.size;
    file->mtime = in.mtime;
    return (int64_t)done;
}

static int64_t ext2_write(struct vfs_node *file, uint64_t offset,
                          const void *buffer, uint64_t length) {
    struct ext2_fs *fs = file->fs;
    if (offset != VFS_APPEND && (offset > 0xFFFFFFFFull || length > 0xFFFFFFFFull - offset)) return -1;
    uint8_t *block_data = kmalloc(fs->block_size);
    if (block_data == NULL) return -1;
    uint64_t done = 0;
    int64_t n;
    do {
        n = write_piece(fs, file, &offset, (const uint8_t *)buffer + done, length - done, block_data);
        if (n > 0) {
            done += (uint64_t)n;
            offset += (uint64_t)n;
        }
    } while (n > 0 && done < length);
    kfree(block_data);
    return n < 0 && done == 0 ? -1 : (int64_t)done;
}

/* Item 83: a page of a file, if it lies in one block of the cache. */
static bool ext2_map_page(const struct vfs_node *file, uint64_t offset, bool shared, struct vfs_page *out) {
    struct ext2_fs *fs = file->fs;
    struct inode in;
    if (!read_inode(fs, (uint32_t)file->id, &in) || (in.mode & MODE_TYPE) != MODE_FILE || offset >= in.size) return false;
    uint64_t valid = in.size - offset;
    if (valid > BCACHE_BLOCK_SIZE) valid = BCACHE_BLOCK_SIZE;
    if (!shared && valid < BCACHE_BLOCK_SIZE) return false;
    uint32_t index = (uint32_t)(offset / fs->block_size), first = block_of(fs, &in, index);
    if (first == 0) return false;                               /* a hole */
    for (uint32_t i = 1; i < BCACHE_BLOCK_SIZE / fs->block_size; i++) {
        if (block_of(fs, &in, index + i) != first + i) return false;
    }
    uint64_t start;
    out->disk = blockdev_disk(fs->disk, &start);
    out->lba = start + (uint64_t)first * fs->sectors_per_block;
    out->frame = bcache_map(out->disk, out->lba, shared, (uint32_t)valid);
    return out->frame != 0;
}

static bool ext2_page_written(const struct vfs_node *file, uint64_t offset, const struct vfs_page *page) {
    struct ext2_fs *fs = file->fs;
    struct inode in;
    if (!begin_op(fs, OP_BLOCKS)) return false;
    mutex_lock(&fs->meta);
    bool ok = read_inode(fs, (uint32_t)file->id, &in) && in.links_count != 0 && offset < in.size;
    if (ok) {
        uint64_t valid = in.size - offset;                      /* it may have grown */
        if (valid > BCACHE_BLOCK_SIZE) valid = BCACHE_BLOCK_SIZE;
        ok = bcache_mapped_written(page->disk, page->lba, page->frame, (uint32_t)valid);
    }
    if (ok) {
        in.mtime = in.ctime = rtc_now();
        ok = write_inode(fs, (uint32_t)file->id, &in, false);
    }
    mutex_unlock(&fs->meta);
    end_op(fs, OP_BLOCKS);
    return ok;
}

/* What tells one file from another (vfs_ops.file_key). */
static uint64_t ext2_file_key(const struct vfs_node *file) {
    return file->id;
}

static bool ext2_truncate(struct vfs_node *file) {
    struct ext2_fs *fs = file->fs;
    struct inode in;
    uint32_t blocks = free_op_blocks(fs);
    if (!begin_op(fs, blocks)) return false;
    bool ok = read_inode(fs, (uint32_t)file->id, &in) && in.links_count != 0;
    if (ok) {
        free_all_blocks(fs, &in);
        in.mtime = in.ctime = rtc_now();
        ok = write_inode(fs, (uint32_t)file->id, &in, false);
    }
    end_op(fs, blocks);
    if (ok) file->size = 0;
    return ok;
}

static bool remove_name(struct ext2_fs *fs, uint32_t dir, const char *name, size_t length) {
    struct lookup l = { name, length, 0 };
    walk_directory(fs, dir, match, &l);
    struct inode in;
    if (l.found == 0 || !read_inode(fs, l.found, &in)) return false;

    bool directory = (in.mode & MODE_TYPE) == MODE_DIRECTORY;
    if (directory) {
        bool not_empty = false;
        walk_directory(fs, l.found, found_any, &not_empty);
        if (not_empty) return false;
    }
    if (remove_entry(fs, dir, name, length) == 0) return false;

    if (directory) {
        in.links_count = 0;                         /* its entry and its "." */
        adjust_links(fs, dir, -1);                  /* its ".." no longer names the parent */
    } else {
        in.links_count--;
    }
    if (in.links_count == 0) {                      /* no names left: free it */
        /* Linux records the time of deletion in dtime; we clear the whole
           inode instead: mode 0 means "unused". */
        drop_inode(fs, l.found, &in);
        return true;
    }
    return write_inode(fs, l.found, &in, false);
}

static bool ext2_remove(const struct vfs_node *dir, const char *name, size_t length) {
    struct ext2_fs *fs = dir->fs;
    uint32_t blocks = free_op_blocks(fs);
    if (!begin_op(fs, blocks)) return false;
    bool ok = remove_name(fs, (uint32_t)dir->id, name, length);
    end_op(fs, blocks);
    return ok;
}

/* Point a directory's ".." at a new parent. ".." is always the second
   entry of the first block. */
static bool set_parent(struct ext2_fs *fs, uint32_t dir, uint32_t parent) {
    struct inode in;
    if (!read_inode(fs, dir, &in)) return false;
    uint8_t *buffer = kmalloc(fs->block_size);
    if (buffer == NULL) return false;
    bool ok = read_block(fs, in.block[0], buffer);
    if (ok) {
        struct dir_entry *dot = (struct dir_entry *)buffer;
        struct dir_entry *dotdot = (struct dir_entry *)(buffer + dot->rec_len);
        ok = entry_ok(fs, dot, 0) && entry_ok(fs, dotdot, dot->rec_len);   /* check before writing */
        if (ok) {
            dotdot->inode = parent;
            ok = write_block(fs, in.block[0], buffer);
        }
    }
    kfree(buffer);
    return ok;
}

static bool rename_entry(struct ext2_fs *fs, uint32_t from, const char *name, size_t length,
                         uint32_t to, const char *new_name, size_t new_length) {
    struct lookup l = { name, length, 0 };
    walk_directory(fs, from, match, &l);
    struct inode in;
    if (l.found == 0 || !read_inode(fs, l.found, &in)) return false;
    bool directory = (in.mode & MODE_TYPE) == MODE_DIRECTORY;

    /* The new name first, then the old one goes: without a journal, if the
       power failed in between, the file would have two names, which e2fsck
       can fix, rather than none, which would lose it. */
    if (!add_entry(fs, to, new_name, new_length, l.found, in.mode)) return false;
    if (remove_entry(fs, from, name, length) == 0) return false;

    if (directory && from != to) {
        /* Its ".." now names the new parent: one link moves across. */
        set_parent(fs, l.found, to);
        adjust_links(fs, from, -1);
        adjust_links(fs, to, +1);
    }
    in.ctime = rtc_now();
    return write_inode(fs, l.found, &in, false);
}

static bool ext2_rename(const struct vfs_node *from, const char *name, size_t length,
                        const struct vfs_node *to, const char *new_name, size_t new_length) {
    struct ext2_fs *fs = from->fs;
    if (new_length > 255 || !begin_op(fs, OP_BLOCKS)) return false;
    bool ok = rename_entry(fs, (uint32_t)from->id, name, length, (uint32_t)to->id, new_name, new_length);
    end_op(fs, OP_BLOCKS);
    return ok;
}

/* The data block of a link whose path is too long for the inode: the path,
   the rest of it zeros. */
static bool fill_link(struct ext2_fs *fs, struct inode *in, uint32_t near, const char *target, size_t length) {
    uint32_t block = block_for_write(fs, in, 0, near, true, NULL);
    uint8_t *buffer = block ? kmalloc(fs->block_size) : NULL;
    if (buffer == NULL) return false;
    memset(buffer, 0, fs->block_size);
    memcpy(buffer, target, length);
    bool ok = write_block(fs, block, buffer);
    kfree(buffer);
    return ok;
}

static bool make_link(struct ext2_fs *fs, uint32_t dir, const char *name, size_t length,
                      const char *target, struct vfs_node *out) {
    size_t target_length = strlen(target);
    uint32_t near = group_of_inode(fs, dir), number = alloc_inode(fs, near, false);
    if (number == 0) return false;
    struct inode in;
    memset(&in, 0, sizeof(in));
    in.mode = MODE_SYMLINK | 0777;               /* a link's own permissions are never used */
    in.links_count = 1;
    in.atime = in.ctime = in.mtime = rtc_now();
    in.size = (uint32_t)target_length;
    bool fast = target_length < sizeof(in.block);
    if (fast) memcpy(in.block, target, target_length);           /* no data block */
    if ((!fast && !fill_link(fs, &in, near, target, target_length)) || !write_inode(fs, number, &in, true) ||
        !add_entry(fs, dir, name, length, number, in.mode)) {
        drop_inode(fs, number, &in);
        return false;
    }
    return make_node(fs, number, name, length, out);
}

static bool ext2_symlink(const struct vfs_node *dir, const char *name, size_t length,
                         const char *target, struct vfs_node *out) {
    struct ext2_fs *fs = dir->fs;
    size_t target_length = strlen(target);
    if (length > 255 || target_length == 0 || target_length >= fs->block_size) return false;
    if (!begin_op(fs, OP_BLOCKS)) return false;
    bool ok = make_link(fs, (uint32_t)dir->id, name, length, target, out);
    end_op(fs, OP_BLOCKS);
    return ok;
}

static bool ext2_link(const struct vfs_node *dir, const char *name, size_t length,
                      const struct vfs_node *file) {
    struct ext2_fs *fs = dir->fs;
    struct inode in;
    if (length > 255 || !begin_op(fs, OP_BLOCKS)) return false;
    bool ok = read_inode(fs, (uint32_t)file->id, &in) &&
              (in.mode & MODE_TYPE) != MODE_DIRECTORY &&         /* would make loops */
              add_entry(fs, (uint32_t)dir->id, name, length, (uint32_t)file->id, in.mode);
    if (ok) {
        in.links_count++;                        /* one more name for the same inode */
        in.ctime = rtc_now();
        ok = write_inode(fs, (uint32_t)file->id, &in, false);
    }
    end_op(fs, OP_BLOCKS);
    return ok;
}

/* chmod and chown (item 71): the permission bits, owner and group. */
static bool ext2_setattr(struct vfs_node *node, uint16_t mode, uint32_t uid, uint32_t gid) {
    struct ext2_fs *fs = node->fs;
    struct inode in;
    if (!begin_op(fs, OP_BLOCKS)) return false;
    bool ok = read_inode(fs, (uint32_t)node->id, &in) && in.links_count != 0;
    if (ok) {
        in.mode = (uint16_t)((in.mode & MODE_TYPE) | (mode & 07777));
        set_owner(&in, uid, gid);
        in.ctime = rtc_now();
        ok = write_inode(fs, (uint32_t)node->id, &in, false);
    }
    end_op(fs, OP_BLOCKS);
    if (!ok) return false;
    node->mode = in.mode;
    node->uid = uid;
    node->gid = gid;
    return true;
}

static bool ext2_usage(void *instance, struct vfs_usage *out) {
    const struct ext2_fs *fs = instance;
    out->block_size = fs->block_size;
    out->blocks = fs->sb.blocks_count;
    out->free = fs->sb.free_blocks;
    out->read_only = fs->read_only || blockdev_disk(fs->disk, &(uint64_t){ 0 })->read_only;
    return true;
}

const struct vfs_ops ext2_ops = {
    .type     = "ext2",
    .root     = ext2_root,
    .lookup   = ext2_lookup,
    .list     = ext2_list,
    .read     = ext2_read,
    .create   = ext2_create,
    .write    = ext2_write,
    .truncate = ext2_truncate,
    .remove   = ext2_remove,
    .rename   = ext2_rename,
    .symlink  = ext2_symlink,
    .link     = ext2_link,
    .setattr  = ext2_setattr,
    .sync     = ext2_sync,
    .commit   = ext2_commit,
    .unmount  = ext2_unmount,
    .usage    = ext2_usage,
    .map_page = ext2_map_page,
    .page_written = ext2_page_written,
    .file_key = ext2_file_key,
    .shared_reads = true,       /* reads only use kmalloc buffers, and what has its own lock */
    .shared_sync = true,        /* fs->ops keeps changes out */
};
