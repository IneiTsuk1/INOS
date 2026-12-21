#include <stdint.h>
#include "ext2.h"
#include "ata.h"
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

/* ---- The driver's state ------------------------------------------------- */

static int drive;
static struct superblock sb;
static uint32_t block_size;         /* 1024, 2048 or 4096                */
static uint32_t sectors_per_block;
static uint32_t group_count;
static uint32_t inode_size;
static struct group_desc *groups;   /* the whole group descriptor table  */
static uint32_t group_table_blocks;
static bool read_only;              /* true if we must not change the disk */

static bool read_block(uint32_t block, void *buffer) {
    if (block >= sb.blocks_count) return false;             /* not on this file system */
    return ata_read(drive, block * sectors_per_block, sectors_per_block, buffer);
}

static bool write_block(uint32_t block, const void *buffer) {
    if (block >= sb.blocks_count) return false;
    return ata_write(drive, block * sectors_per_block, sectors_per_block, buffer);
}

/* A damaged or hostile disk can hold any numbers in its superblock. The
   code below divides by some of them, sizes buffers with others and indexes
   the group table with the rest, so check them all before using any. */
static const char *superblock_problem(void) {
    uint32_t size = 1024u << sb.log_block_size;
    uint32_t inode_bytes = sb.rev_level == 0 ? 128 : sb.inode_size;
    if (sb.blocks_per_group == 0 || sb.inodes_per_group == 0) return "a group of size 0";
    if (sb.blocks_per_group > size * 8 || sb.inodes_per_group > size * 8)
        return "a group bigger than its one-block bitmap";
    if (inode_bytes < 128 || inode_bytes > size || (inode_bytes & (inode_bytes - 1)))
        return "a bad inode size";
    if (sb.first_data_block != (size == 1024 ? 1u : 0u)) return "a bad first data block";
    if (sb.blocks_count <= sb.first_data_block) return "no blocks";
    if ((uint64_t)sb.blocks_count * (size / SECTOR_SIZE) > ata_sector_count(drive))
        return "more blocks than the disk has";
    uint64_t groups = (sb.blocks_count - sb.first_data_block + sb.blocks_per_group - 1) /
                      sb.blocks_per_group;
    if (sb.inodes_count == 0 || sb.inodes_count > groups * sb.inodes_per_group)
        return "more inodes than its groups hold";
    return NULL;
}

bool ext2_init(int disk) {
    drive = disk;
    uint8_t raw[1024];
    if (!ata_read(drive, 2, 2, raw)) return false;          /* bytes 1024-2047 */
    memcpy(&sb, raw, sizeof(sb));

    if (sb.magic != EXT2_MAGIC) {
        kprintf("ext2: no ext2 file system on this disk\n");
        return false;
    }
    if (sb.log_block_size > 2) {
        kprintf("ext2: blocks bigger than 4 KiB are not supported\n");
        return false;
    }
    uint32_t unknown = sb.feature_incompat & ~INCOMPAT_FILETYPE;
    if (unknown & INCOMPAT_EXTENTS) {
        kprintf("ext2: this is ext4 (it uses extents). Make the disk with mke2fs -t ext2\n");
        return false;
    }
    if (unknown) {
        kprintf("ext2: the disk needs features we do not know (0x%x)\n", unknown);
        return false;
    }
    read_only = false;
    if (sb.feature_compat & COMPAT_JOURNAL) {
        kprintf("ext2: the disk has a journal (ext3): mounting it read-only\n");
        read_only = true;
    }
    if (sb.feature_ro_compat & ~RO_COMPAT_KNOWN) {
        kprintf("ext2: unknown read-only features: mounting it read-only\n");
        read_only = true;
    }

    const char *problem = superblock_problem();
    if (problem) {
        kprintf("ext2: the superblock is damaged (%s)\n", problem);
        return false;
    }

    block_size        = 1024 << sb.log_block_size;
    sectors_per_block = block_size / SECTOR_SIZE;
    inode_size        = sb.rev_level == 0 ? 128 : sb.inode_size;
    group_count       = (sb.blocks_count - sb.first_data_block + sb.blocks_per_group - 1)
                        / sb.blocks_per_group;

    /* The group descriptor table starts in the block after the superblock. */
    uint32_t table_bytes  = group_count * sizeof(struct group_desc);
    group_table_blocks = (table_bytes + block_size - 1) / block_size;
    groups = kmalloc(group_table_blocks * block_size);
    if (groups == NULL) return false;
    for (uint32_t i = 0; i < group_table_blocks; i++) {
        if (!read_block(sb.first_data_block + 1 + i, (uint8_t *)groups + i * block_size)) {
            return false;
        }
    }

    char name[17];
    memcpy(name, sb.volume_name, 16);
    name[16] = '\0';
    kprintf("ext2: volume %s, %u-byte blocks, %u groups, %u of %u inodes free\n",
            name[0] ? name : "(no name)", block_size, group_count,
            sb.free_inodes, sb.inodes_count);
    return true;
}

/* ---- Inodes and their blocks -------------------------------------------- */

static bool read_inode(uint32_t number, struct inode *out) {
    if (number == 0 || number > sb.inodes_count) return false;
    uint32_t group = (number - 1) / sb.inodes_per_group;   /* inodes count from 1 */
    uint32_t index = (number - 1) % sb.inodes_per_group;
    uint32_t byte  = index * inode_size;                    /* into the inode table */

    uint8_t *buffer = kmalloc(block_size);
    if (buffer == NULL) return false;
    bool ok = read_block(groups[group].inode_table + byte / block_size, buffer);
    if (ok) memcpy(out, buffer + byte % block_size, sizeof(*out));
    kfree(buffer);
    return ok;
}

/* Entry `index` of a block full of block numbers. 0 if `block` is 0. */
static uint32_t read_pointer(uint32_t block, uint32_t index) {
    if (block == 0) return 0;
    uint32_t *pointers = kmalloc(block_size);
    if (pointers == NULL) return 0;
    uint32_t result = read_block(block, pointers) ? pointers[index] : 0;
    kfree(pointers);
    return result;
}

/* Which disk block holds block `index` of the file? 0 means "none": a
   hole, which reads as zeros. */
static uint32_t block_of(const struct inode *in, uint32_t index) {
    uint32_t per_block = block_size / 4;         /* block numbers per block */
    if (index < 12) return in->block[index];     /* direct                  */
    index -= 12;
    if (index < per_block) {                     /* singly indirect         */
        return read_pointer(in->block[12], index);
    }
    index -= per_block;
    if (index < per_block * per_block) {         /* doubly indirect         */
        uint32_t middle = read_pointer(in->block[13], index / per_block);
        return read_pointer(middle, index % per_block);
    }
    return 0;                                    /* triply indirect: not supported */
}

/* Fill in a vfs_node for inode `number`, called `name`. */
static bool make_node(uint32_t number, const char *name, size_t length, struct vfs_node *out) {
    struct inode in;
    if (!read_inode(number, &in)) return false;
    if (length >= VFS_NAME_MAX) length = VFS_NAME_MAX - 1;
    memcpy(out->name, name, length);
    out->name[length] = '\0';
    out->is_directory = (in.mode & MODE_TYPE) == MODE_DIRECTORY;
    out->size = out->is_directory ? 0 : in.size;
    out->mode = in.mode;
    out->links = in.links_count;
    out->mtime = in.mtime;
    out->id = number;
    out->ops = &ext2_ops;
    return true;
}

/* ---- Directories -------------------------------------------------------- */

/* Does the entry at `offset` fit inside the block? A damaged or hostile disk
   could hold any numbers here, so check them before following rec_len. */
static bool entry_ok(const struct dir_entry *e, uint32_t offset) {
    uint32_t left = block_size - offset;
    return left >= 8 && e->rec_len >= 8 && e->rec_len <= left &&
           (e->rec_len & 3) == 0 && e->name_len <= e->rec_len - 8;
}

/* Call `fn` for every used entry in directory `dir`, except "." and "..".
   Stops early if `fn` returns false. */
static void walk_directory(uint32_t dir, bool (*fn)(const struct dir_entry *, void *),
                           void *context) {
    struct inode in;
    if (!read_inode(dir, &in)) return;
    uint8_t *buffer = kmalloc(block_size);
    if (buffer == NULL) return;

    for (uint32_t i = 0; i < (in.size + block_size - 1) / block_size; i++) {
        uint32_t block = block_of(&in, i);
        if (block == 0 || !read_block(block, buffer)) break;
        for (uint32_t offset = 0; offset < block_size; ) {
            struct dir_entry *e = (struct dir_entry *)(buffer + offset);
            if (!entry_ok(e, offset)) break;                 /* damaged: stop */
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

struct listing { vfs_visit visit; void *context; };

static bool visit_entry(const struct dir_entry *e, void *context) {
    struct listing *l = context;
    struct vfs_node node;
    if (!make_node(e->inode, e->name, e->name_len, &node)) return true;
    return l->visit(&node, l->context);
}

/* ---- Writing: saving the driver's tables --------------------------------- */

/* Write our copy of the superblock back to byte 1024 of the disk. Only the
   fields in struct superblock change; the rest of the 1024 bytes stay. */
static bool save_superblock(void) {
    uint8_t raw[1024];
    if (!ata_read(drive, 2, 2, raw)) return false;
    memcpy(raw, &sb, sizeof(sb));
    return ata_write(drive, 2, 2, raw);
}

/* Write the group descriptor table back to the disk. */
static bool save_groups(void) {
    for (uint32_t i = 0; i < group_table_blocks; i++) {
        if (!write_block(sb.first_data_block + 1 + i, (uint8_t *)groups + i * block_size)) {
            return false;
        }
    }
    return true;
}

/* Write an inode back to the inode table. With `fresh`, the rest of its
   slot (inodes can be bigger than struct inode) is cleared too. */
static bool write_inode(uint32_t number, const struct inode *in, bool fresh) {
    uint32_t group = (number - 1) / sb.inodes_per_group;
    uint32_t index = (number - 1) % sb.inodes_per_group;
    uint32_t byte  = index * inode_size;
    uint32_t block = groups[group].inode_table + byte / block_size;

    uint8_t *buffer = kmalloc(block_size);
    if (buffer == NULL) return false;
    bool ok = read_block(block, buffer);
    if (ok) {
        if (fresh) memset(buffer + byte % block_size, 0, inode_size);
        memcpy(buffer + byte % block_size, in, sizeof(*in));
        ok = write_block(block, buffer);
    }
    kfree(buffer);
    return ok;
}

/* ---- Writing: allocating blocks and inodes ------------------------------ */

/* Find a 0 bit among the first `count` bits of a bitmap block, set it, and
   save the bitmap. Returns the bit's number, or -1 if all are taken. */
static int64_t take_bit(uint32_t bitmap_block, uint32_t count) {
    uint8_t *bitmap = kmalloc(block_size);
    if (bitmap == NULL || !read_block(bitmap_block, bitmap)) {
        kfree(bitmap);
        return -1;
    }
    int64_t found = -1;
    for (uint32_t i = 0; i < count; i++) {
        if (!(bitmap[i / 8] & (1 << (i % 8)))) {
            bitmap[i / 8] |= 1 << (i % 8);
            found = write_block(bitmap_block, bitmap) ? (int64_t)i : -1;
            break;
        }
    }
    kfree(bitmap);
    return found;
}

/* Clear bit `bit` of a bitmap block. */
static bool clear_bit(uint32_t bitmap_block, uint32_t bit) {
    uint8_t *bitmap = kmalloc(block_size);
    if (bitmap == NULL || !read_block(bitmap_block, bitmap)) {
        kfree(bitmap);
        return false;
    }
    bitmap[bit / 8] &= ~(1 << (bit % 8));
    bool ok = write_block(bitmap_block, bitmap);
    kfree(bitmap);
    return ok;
}

/* Take a free block, preferably in group `near`, and fill it with zeros.
   Returns its number, or 0 if the disk is full. */
static uint32_t alloc_block(uint32_t near) {
    for (uint32_t n = 0; n < group_count; n++) {
        uint32_t g = (near + n) % group_count;
        if (groups[g].free_blocks == 0) continue;
        /* The last group can be smaller than the others. */
        uint32_t first = sb.first_data_block + g * sb.blocks_per_group;
        uint32_t count = sb.blocks_count - first;
        if (count > sb.blocks_per_group) count = sb.blocks_per_group;

        int64_t bit = take_bit(groups[g].block_bitmap, count);
        if (bit < 0) continue;
        groups[g].free_blocks--;
        sb.free_blocks--;
        uint32_t block = first + bit;
        uint8_t *zeros = kmalloc(block_size);
        if (zeros == NULL) return 0;
        memset(zeros, 0, block_size);
        bool ok = write_block(block, zeros) && save_groups() && save_superblock();
        kfree(zeros);
        return ok ? block : 0;
    }
    return 0;
}

static void free_block(uint32_t block) {
    if (block < sb.first_data_block || block >= sb.blocks_count) return;   /* 0, or damaged */
    uint32_t g = (block - sb.first_data_block) / sb.blocks_per_group;
    uint32_t bit = (block - sb.first_data_block) % sb.blocks_per_group;
    if (clear_bit(groups[g].block_bitmap, bit)) {
        groups[g].free_blocks++;
        sb.free_blocks++;
    }
}

/* Take a free inode, preferably in group `near`. 0 if there are none. */
static uint32_t alloc_inode(uint32_t near, bool directory) {
    for (uint32_t n = 0; n < group_count; n++) {
        uint32_t g = (near + n) % group_count;
        if (groups[g].free_inodes == 0) continue;
        int64_t bit = take_bit(groups[g].inode_bitmap, sb.inodes_per_group);
        if (bit < 0) continue;
        groups[g].free_inodes--;
        if (directory) groups[g].used_dirs++;
        sb.free_inodes--;
        if (!save_groups() || !save_superblock()) return 0;
        return g * sb.inodes_per_group + bit + 1;            /* inodes count from 1 */
    }
    return 0;
}

static void free_inode(uint32_t number, bool directory) {
    if (number == 0 || number > sb.inodes_count) return;
    uint32_t g = (number - 1) / sb.inodes_per_group;
    if (clear_bit(groups[g].inode_bitmap, (number - 1) % sb.inodes_per_group)) {
        groups[g].free_inodes++;
        if (directory) groups[g].used_dirs--;
        sb.free_inodes++;
    }
}

static uint32_t group_of_inode(uint32_t number) {
    return (number - 1) / sb.inodes_per_group;
}

/* ---- Writing: giving a file blocks --------------------------------------- */

/* Set entry `index` of a block full of block numbers. */
static bool write_pointer(uint32_t block, uint32_t index, uint32_t value) {
    uint32_t *pointers = kmalloc(block_size);
    if (pointers == NULL) return false;
    bool ok = read_block(block, pointers);
    if (ok) {
        pointers[index] = value;
        ok = write_block(block, pointers);
    }
    kfree(pointers);
    return ok;
}

/* Make sure *slot points at a block (an indirect block), allocating one
   if needed. False if the disk is full. */
static bool ensure_block(struct inode *in, uint32_t *slot, uint32_t near) {
    if (*slot != 0) return true;
    *slot = alloc_block(near);
    if (*slot == 0) return false;
    in->sectors += sectors_per_block;        /* indirect blocks count as used */
    return true;
}

/* Like block_of, but gives the file a new block if it has none there.
   The caller writes the inode afterwards. 0 if the disk is full. */
static uint32_t block_for_write(struct inode *in, uint32_t index, uint32_t near) {
    uint32_t existing = block_of(in, index);
    if (existing != 0) return existing;

    uint32_t per_block = block_size / 4;
    uint32_t block = alloc_block(near);
    if (block == 0) return 0;
    in->sectors += sectors_per_block;

    if (index < 12) {
        in->block[index] = block;
        return block;
    }
    index -= 12;
    if (index < per_block) {
        if (!ensure_block(in, &in->block[12], near) ||
            !write_pointer(in->block[12], index, block)) return 0;
        return block;
    }
    index -= per_block;
    if (index < per_block * per_block) {
        if (!ensure_block(in, &in->block[13], near)) return 0;
        uint32_t middle = read_pointer(in->block[13], index / per_block);
        if (middle == 0) {
            if (!ensure_block(in, &middle, near) ||
                !write_pointer(in->block[13], index / per_block, middle)) return 0;
        }
        if (!write_pointer(middle, index % per_block, block)) return 0;
        return block;
    }
    free_block(block);                       /* too big for this driver */
    in->sectors -= sectors_per_block;
    return 0;
}

/* Free every block in a block of block numbers, `depth` levels deep, and
   then the block itself. */
static void free_tree(uint32_t block, int depth) {
    if (block == 0) return;
    if (depth > 0) {
        uint32_t *pointers = kmalloc(block_size);
        if (pointers != NULL && read_block(block, pointers)) {
            for (uint32_t i = 0; i < block_size / 4; i++) free_tree(pointers[i], depth - 1);
        }
        kfree(pointers);
    }
    free_block(block);
}

/* Give back all of a file's blocks. The caller writes the inode. */
static void free_all_blocks(struct inode *in) {
    if (is_fast_link(in)) {                   /* block[] holds text, not block numbers */
        memset(in->block, 0, sizeof(in->block));
        in->size = 0;
        return;
    }
    for (int i = 0; i < 12; i++) free_tree(in->block[i], 0);
    free_tree(in->block[12], 1);
    free_tree(in->block[13], 2);
    free_tree(in->block[14], 3);
    memset(in->block, 0, sizeof(in->block));
    in->sectors = 0;
    in->size = 0;
    save_groups();
    save_superblock();
}

/* ---- Writing: directory entries ------------------------------------------ */

/* The space an entry with a name of `length` bytes needs: 8 bytes, then the
   name, rounded up to a multiple of 4. */
static uint32_t entry_size(uint32_t length) {
    return (8 + length + 3) & ~3u;
}

/* The file_type byte of a directory entry, from the inode's mode. */
static uint8_t file_type_for(uint16_t mode) {
    if (!(sb.feature_incompat & INCOMPAT_FILETYPE)) return 0;
    if ((mode & MODE_TYPE) == MODE_DIRECTORY) return 2;
    if ((mode & MODE_TYPE) == MODE_SYMLINK) return 7;
    return 1;                                    /* a regular file */
}

/* Put an entry for inode `number` in directory `dir`. */
static bool add_entry(uint32_t dir, const char *name, size_t length, uint32_t number,
                      uint16_t mode) {
    struct inode in;
    if (!read_inode(dir, &in)) return false;
    uint32_t needed = entry_size(length);
    uint8_t *buffer = kmalloc(block_size);
    if (buffer == NULL) return false;

    /* Look for an entry with enough room after it, or an unused one. */
    uint32_t blocks = in.size / block_size;
    for (uint32_t i = 0; i < blocks; i++) {
        uint32_t block = block_of(&in, i);
        if (block == 0 || !read_block(block, buffer)) break;
        for (uint32_t offset = 0; offset < block_size; ) {
            struct dir_entry *e = (struct dir_entry *)(buffer + offset);
            if (!entry_ok(e, offset)) break;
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
                fresh->file_type = file_type_for(mode);
                memcpy(fresh->name, name, length);
                bool ok = write_block(block, buffer);
                kfree(buffer);
                return ok;
            }
            offset += e->rec_len;
        }
    }

    /* No room: give the directory one more block, holding just this entry. */
    uint32_t block = block_for_write(&in, blocks, group_of_inode(dir));
    if (block == 0) {
        kfree(buffer);
        return false;
    }
    memset(buffer, 0, block_size);
    struct dir_entry *e = (struct dir_entry *)buffer;
    e->inode = number;
    e->rec_len = block_size;                        /* the whole block */
    e->name_len = length;
    e->file_type = file_type_for(mode);
    memcpy(e->name, name, length);
    in.size += block_size;
    bool ok = write_block(block, buffer) && write_inode(dir, &in, false);
    kfree(buffer);
    return ok;
}

/* Take the entry called `name` out of directory `dir`. Returns its inode
   number, or 0 if there is none. */
static uint32_t remove_entry(uint32_t dir, const char *name, size_t length) {
    struct inode in;
    if (!read_inode(dir, &in)) return 0;
    uint8_t *buffer = kmalloc(block_size);
    if (buffer == NULL) return 0;

    for (uint32_t i = 0; i < in.size / block_size; i++) {
        uint32_t block = block_of(&in, i);
        if (block == 0 || !read_block(block, buffer)) break;
        struct dir_entry *previous = NULL;
        for (uint32_t offset = 0; offset < block_size; ) {
            struct dir_entry *e = (struct dir_entry *)(buffer + offset);
            if (!entry_ok(e, offset)) break;
            if (e->inode != 0 && e->name_len == length && memcmp(e->name, name, length) == 0) {
                uint32_t number = e->inode;
                /* The entry before takes over its space. The first entry in a
                   block has none before it, so it is just marked unused. */
                if (previous) previous->rec_len += e->rec_len;
                else e->inode = 0;
                bool ok = write_block(block, buffer);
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

/* ---- The VFS operations ------------------------------------------------- */

static void ext2_root(struct vfs_node *out) {
    if (!make_node(ROOT_INODE, "/", 1, out)) {
        *out = (struct vfs_node){ .name = "/", .is_directory = true,
                                  .id = ROOT_INODE, .ops = &ext2_ops };
    }
}

static bool ext2_lookup(const struct vfs_node *dir, const char *name, size_t length,
                        struct vfs_node *out) {
    struct lookup l = { name, length, 0 };
    walk_directory(dir->id, match, &l);       /* ext2 names are case-sensitive */
    return l.found != 0 && make_node(l.found, name, length, out);
}

static void ext2_list(const struct vfs_node *dir, vfs_visit visit, void *context) {
    struct listing l = { visit, context };
    walk_directory(dir->id, visit_entry, &l);
}

static int64_t ext2_read(const struct vfs_node *file, uint64_t offset,
                         void *buffer, uint64_t length) {
    struct inode in;
    if (!read_inode(file->id, &in)) return -1;
    if (is_fast_link(&in)) {                         /* the text is in block[] */
        if (offset >= in.size) return 0;
        if (length > in.size - offset) length = in.size - offset;
        memcpy(buffer, (uint8_t *)in.block + offset, length);
        return length;
    }
    uint8_t *block_data = kmalloc(block_size);
    if (block_data == NULL) return -1;

    uint8_t *out = buffer;
    uint64_t done = 0;
    while (done < length) {
        uint64_t position = offset + done;
        uint32_t block = block_of(&in, position / block_size);
        if (block == 0) {
            memset(block_data, 0, block_size);                /* a hole */
        } else if (!read_block(block, block_data)) {
            kfree(block_data);
            return -1;
        }
        uint64_t start = position % block_size;
        uint64_t chunk = block_size - start;
        if (chunk > length - done) chunk = length - done;
        memcpy(out + done, block_data + start, chunk);
        done += chunk;
    }
    kfree(block_data);
    return done;
}

static bool ext2_create(const struct vfs_node *dir, const char *name, size_t length,
                        bool directory, struct vfs_node *out) {
    if (read_only || length > 255) return false;
    for (size_t i = 0; i < length; i++) if (name[i] == '/') return false;

    uint32_t near = group_of_inode(dir->id);       /* keep it near its directory */
    uint32_t number = alloc_inode(near, directory);
    if (number == 0) return false;

    struct inode in;
    memset(&in, 0, sizeof(in));
    in.atime = in.ctime = in.mtime = rtc_now();  /* made just now */
    if (directory) {
        in.mode = MODE_DIRECTORY | 0755;            /* rwxr-xr-x */
        in.links_count = 2;                         /* its entry, and its own "." */
        /* A directory starts with one block holding "." and "..". */
        uint32_t block = block_for_write(&in, 0, near);
        uint8_t *buffer = kmalloc(block_size);
        if (block == 0 || buffer == NULL) {
            kfree(buffer);
            free_block(block);
            free_inode(number, true);
            save_groups();
            save_superblock();
            return false;
        }
        memset(buffer, 0, block_size);
        struct dir_entry *dot = (struct dir_entry *)buffer;
        dot->inode = number;
        dot->rec_len = 12;
        dot->name_len = 1;
        dot->file_type = file_type_for(MODE_DIRECTORY);
        dot->name[0] = '.';
        struct dir_entry *dotdot = (struct dir_entry *)(buffer + 12);
        dotdot->inode = dir->id;
        dotdot->rec_len = block_size - 12;          /* the rest of the block */
        dotdot->name_len = 2;
        dotdot->file_type = file_type_for(MODE_DIRECTORY);
        dotdot->name[0] = '.';
        dotdot->name[1] = '.';
        write_block(block, buffer);
        kfree(buffer);
        in.size = block_size;

        /* The new ".." names the parent, so the parent has one more link. */
        struct inode parent;
        if (read_inode(dir->id, &parent)) {
            parent.links_count++;
            write_inode(dir->id, &parent, false);
        }
    } else {
        in.mode = MODE_FILE | 0644;                 /* rw-r--r-- */
        in.links_count = 1;
    }
    if (!write_inode(number, &in, true) || !add_entry(dir->id, name, length, number, in.mode)) {
        return false;
    }
    return make_node(number, name, length, out);
}

static int64_t ext2_write(struct vfs_node *file, uint64_t offset,
                          const void *buffer, uint64_t length) {
    struct inode in;
    if (read_only || !read_inode(file->id, &in)) return -1;
    if (offset + length > 0xFFFFFFFFull) return -1;   /* we only keep 32-bit sizes */
    uint8_t *block_data = kmalloc(block_size);
    if (block_data == NULL) return -1;

    const uint8_t *in_data = buffer;
    uint32_t near = group_of_inode(file->id);
    uint64_t done = 0;
    while (done < length) {
        uint64_t position = offset + done;
        uint32_t block = block_for_write(&in, position / block_size, near);
        if (block == 0) break;                         /* disk full */
        uint64_t start = position % block_size;
        uint64_t chunk = block_size - start;
        if (chunk > length - done) chunk = length - done;
        /* Changing part of a block: read it first, to keep the rest. */
        if (chunk < block_size && !read_block(block, block_data)) break;
        memcpy(block_data + start, in_data + done, chunk);
        if (!write_block(block, block_data)) break;
        done += chunk;
    }
    kfree(block_data);

    if (offset + done > in.size) in.size = offset + done;
    in.mtime = in.ctime = rtc_now();             /* even a 0-byte write (touch) */
    if (!write_inode(file->id, &in, false)) return -1;
    file->size = in.size;
    file->mtime = in.mtime;
    return done;
}

static bool ext2_truncate(struct vfs_node *file) {
    struct inode in;
    if (read_only || !read_inode(file->id, &in)) return false;
    free_all_blocks(&in);
    in.mtime = in.ctime = rtc_now();
    file->size = 0;
    return write_inode(file->id, &in, false);
}

static bool ext2_remove(const struct vfs_node *dir, const char *name, size_t length) {
    if (read_only) return false;
    struct lookup l = { name, length, 0 };
    walk_directory(dir->id, match, &l);
    struct inode in;
    if (l.found == 0 || !read_inode(l.found, &in)) return false;

    bool directory = (in.mode & MODE_TYPE) == MODE_DIRECTORY;
    if (directory) {
        bool not_empty = false;
        walk_directory(l.found, found_any, &not_empty);
        if (not_empty) return false;
    }
    if (remove_entry(dir->id, name, length) == 0) return false;

    if (directory) {
        in.links_count = 0;                         /* its entry and its "." */
        struct inode parent;                        /* its ".." no longer names the parent */
        if (read_inode(dir->id, &parent)) {
            parent.links_count--;
            write_inode(dir->id, &parent, false);
        }
    } else {
        in.links_count--;
    }
    if (in.links_count == 0) {                      /* no names left: free it */
        free_all_blocks(&in);
        free_inode(l.found, directory);
        save_groups();
        save_superblock();
        /* Linux records the time of deletion in dtime. We have no clock,
           so we clear the whole inode instead: mode 0 means "unused". */
        memset(&in, 0, sizeof(in));
    }
    return write_inode(l.found, &in, false);
}

/* Point a directory's ".." at a new parent. ".." is always the second
   entry of the first block. */
static bool set_parent(uint32_t dir, uint32_t parent) {
    struct inode in;
    if (!read_inode(dir, &in)) return false;
    uint8_t *buffer = kmalloc(block_size);
    if (buffer == NULL) return false;
    bool ok = read_block(in.block[0], buffer);
    if (ok) {
        struct dir_entry *dot = (struct dir_entry *)buffer;
        struct dir_entry *dotdot = (struct dir_entry *)(buffer + dot->rec_len);
        ok = entry_ok(dot, 0) && entry_ok(dotdot, dot->rec_len);   /* check before writing */
        if (ok) {
            dotdot->inode = parent;
            ok = write_block(in.block[0], buffer);
        }
    }
    kfree(buffer);
    return ok;
}

/* Add `change` to the link count of inode `number`. */
static void adjust_links(uint32_t number, int change) {
    struct inode in;
    if (read_inode(number, &in)) {
        in.links_count += change;
        write_inode(number, &in, false);
    }
}

static bool ext2_rename(const struct vfs_node *from, const char *name, size_t length,
                        const struct vfs_node *to, const char *new_name, size_t new_length) {
    if (read_only || new_length > 255) return false;
    struct lookup l = { name, length, 0 };
    walk_directory(from->id, match, &l);
    struct inode in;
    if (l.found == 0 || !read_inode(l.found, &in)) return false;
    bool directory = (in.mode & MODE_TYPE) == MODE_DIRECTORY;

    /* The new name first, then the old one goes: if the power failed in
       between, the file would have two names, which e2fsck can fix,
       rather than none, which would lose it. */
    if (!add_entry(to->id, new_name, new_length, l.found, in.mode)) return false;
    if (remove_entry(from->id, name, length) == 0) return false;

    if (directory && from->id != to->id) {
        /* Its ".." now names the new parent: one link moves across. */
        set_parent(l.found, to->id);
        adjust_links(from->id, -1);
        adjust_links(to->id, +1);
    }
    in.ctime = rtc_now();
    return write_inode(l.found, &in, false);
}

static bool ext2_symlink(const struct vfs_node *dir, const char *name, size_t length,
                         const char *target, struct vfs_node *out) {
    size_t target_length = strlen(target);
    if (read_only || length > 255 || target_length == 0 || target_length >= block_size) {
        return false;
    }
    uint32_t number = alloc_inode(group_of_inode(dir->id), false);
    if (number == 0) return false;

    struct inode in;
    memset(&in, 0, sizeof(in));
    in.mode = MODE_SYMLINK | 0777;               /* a link's own permissions are never used */
    in.links_count = 1;
    in.atime = in.ctime = in.mtime = rtc_now();
    in.size = target_length;
    uint8_t *buffer = NULL;
    if (target_length < sizeof(in.block)) {
        memcpy(in.block, target, target_length);  /* fast: no data block */
    } else {
        /* slow: one data block holding the path, the rest of it zeros */
        buffer = kmalloc(block_size);
        uint32_t block = buffer ? block_for_write(&in, 0, group_of_inode(dir->id)) : 0;
        if (block == 0) {
            kfree(buffer);
            free_inode(number, false);
            save_groups();
            save_superblock();
            return false;
        }
        memset(buffer, 0, block_size);
        memcpy(buffer, target, target_length);
        write_block(block, buffer);
        kfree(buffer);
    }
    if (!write_inode(number, &in, true) || !add_entry(dir->id, name, length, number, in.mode)) {
        return false;
    }
    return make_node(number, name, length, out);
}

static bool ext2_link(const struct vfs_node *dir, const char *name, size_t length,
                      const struct vfs_node *file) {
    struct inode in;
    if (read_only || length > 255 || !read_inode(file->id, &in)) return false;
    if ((in.mode & MODE_TYPE) == MODE_DIRECTORY) return false;   /* would make loops */
    if (!add_entry(dir->id, name, length, file->id, in.mode)) return false;
    in.links_count++;                            /* one more name for the same inode */
    in.ctime = rtc_now();
    return write_inode(file->id, &in, false);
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
};
