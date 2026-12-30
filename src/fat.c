#include "fat.h"
#include "bcache.h"
#include "blockdev.h"
#include "heap.h"
#include "mutex.h"
#include "print.h"
#include "string.h"
#include "rtc.h"

/* One mounted FAT32 file system. The VFS hands it back in every node
   (vfs_node.fs), so several FAT disks or partitions can be mounted. */
struct fat_fs {
    struct blockdev *disk;
    /* Where things are on the disk, worked out from the boot sector. All
       in 512-byte sectors, whatever the file system's own sectors are. */
    uint32_t sectors_per_cluster;
    uint32_t fat_start;             /* first sector of the first FAT        */
    uint32_t data_start;            /* first sector of cluster 2            */
    uint32_t root_cluster;          /* first cluster of the root directory  */
    uint32_t cluster_bytes;
    uint32_t fat_count, fat_size;   /* how many FATs (kept the same), and their length */
    uint32_t cluster_count;         /* clusters 2 .. cluster_count + 1 exist */
    uint32_t fsinfo_sector;         /* the FSInfo sector, which counts free clusters */
    uint32_t free_hint;             /* where to start looking for a free cluster */
    /* Files may be written at the same time (item 85). What they share is
       guarded by this: the FATs, the directory entries, and the fields
       below. Not held while file data moves. Whoever has the mount alone
       (everything that changes names or frees clusters) needs no lock. */
    struct mutex meta;
    bool dirty;                     /* the boot sector says "not cleanly unmounted" */
    bool read_only;
    /* Bumped whenever clusters are freed: a read position remembered in a
       node (item 2) is only trusted if no chain has changed since. */
    uint32_t free_generation;
    uint32_t free_clusters;         /* or FREE_UNKNOWN, until somebody counts them */
};

#define FREE_UNKNOWN 0xFFFFFFFF

/* A node's id: its first cluster (low 32 bits), and where its directory
   entry is (high 32 bits: sector * 16 + index), so that writes can update
   its size there. The root directory has no entry: 0. */
#define NODE_CLUSTER(node) ((uint32_t)(node)->id)
#define NODE_ENTRY(node)   ((uint32_t)((node)->id >> 32))

#define END_OF_CHAIN   0x0FFFFFF8   /* FAT values from here up mean "last cluster" */
#define BAD_CLUSTER    0x0FFFFFF7
#define ATTR_DIRECTORY 0x10
#define ATTR_VOLUME_ID 0x08
#define ATTR_ARCHIVE   0x20         /* "changed since the last backup": new files have it */
#define ATTR_LONG_NAME 0x0F         /* a piece of a long file name */
#define FREE_CLUSTER   0
#define END_MARK       0x0FFFFFFF   /* what we write for "last cluster" */
#define DELETED        0xE5         /* first name byte of a deleted entry */
#define LFN_LAST       0x40         /* in a long-name piece's order byte: the last piece */
#define LFN_CHARS      13           /* characters per long-name piece */
#define STATE_OFFSET   65           /* boot sector: the FAT32 "state" byte (Linux) */
#define STATE_DIRTY    0x01         /*   bit 0: mounted, not cleanly unmounted     */

/* A directory entry exactly as it is stored on the disk: 32 bytes. */
struct __attribute__((packed)) dir_entry {
    char name[8];                   /* padded with spaces          */
    char ext[3];
    uint8_t attributes;
    uint8_t lowercase;              /* bit 3: name, bit 4: extension */
    uint8_t created[7];
    uint16_t cluster_high;
    uint8_t modified[4];
    uint16_t cluster_low;
    uint32_t size;
};
_Static_assert(sizeof(struct dir_entry) == 32, "directory entries are 32 bytes");

/* A piece of a long file name (VFAT): 13 UCS-2 characters, stored just
   before the 8.3 entry it belongs to, the last piece first. */
struct __attribute__((packed)) lfn_entry {
    uint8_t order;                  /* 1, 2, ...; LFN_LAST on the last piece */
    uint16_t name1[5];
    uint8_t attributes;             /* ATTR_LONG_NAME */
    uint8_t type;                   /* 0 */
    uint8_t checksum;               /* of the 8.3 name it belongs to */
    uint16_t name2[6];
    uint16_t cluster;               /* 0 */
    uint16_t name3[2];
};
_Static_assert(sizeof(struct lfn_entry) == 32, "long-name pieces are 32 bytes");

static uint16_t read16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t read32(const uint8_t *p) { return read16(p) | ((uint32_t)read16(p + 2) << 16); }
static void write32(uint8_t *p, uint32_t v) {
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

static bool disk_read(struct fat_fs *fs, uint32_t lba, uint32_t count, void *buffer) {
    return blockdev_read(fs->disk, lba, count, buffer);
}

static bool disk_write(struct fat_fs *fs, uint32_t lba, uint32_t count, const void *buffer) {
    return blockdev_write(fs->disk, lba, count, buffer);
}

static uint32_t cluster_to_sector(struct fat_fs *fs, uint32_t cluster) {
    return fs->data_start + (cluster - 2) * fs->sectors_per_cluster;
}

static bool valid_cluster(struct fat_fs *fs, uint32_t cluster) {
    return cluster >= 2 && cluster < fs->cluster_count + 2;
}

/* Look up the cluster that follows `cluster` in the file allocation table.
   (The block cache keeps the FAT's sectors, so this is a memory read.) */
static uint32_t next_cluster(struct fat_fs *fs, uint32_t cluster) {
    if (!valid_cluster(fs, cluster)) return END_OF_CHAIN;
    uint8_t sector[SECTOR_SIZE];
    uint32_t offset = cluster * 4;                /* 4 bytes per FAT32 entry */
    if (!disk_read(fs, fs->fat_start + offset / SECTOR_SIZE, 1, sector)) return END_OF_CHAIN;
    uint32_t next = read32(sector + offset % SECTOR_SIZE) & 0x0FFFFFFF;   /* top 4 bits are reserved */
    /* A damaged FAT could point anywhere: treat that as the end. */
    if (next != FREE_CLUSTER && next < END_OF_CHAIN && !valid_cluster(fs, next)) return END_OF_CHAIN;
    return next;
}

/* ---- Names ---------------------------------------------------------------- */

/* Turn "HELLO   " + "TXT" into "HELLO.TXT", honouring the lowercase flags. */
static void format_name(const struct dir_entry *e, char *out) {
    int n = 0;
    for (int i = 0; i < 8 && e->name[i] != ' '; i++) {
        char c = e->name[i];
        out[n++] = (e->lowercase & 0x08 && c >= 'A' && c <= 'Z') ? c + 32 : c;
    }
    if (e->ext[0] != ' ') {
        out[n++] = '.';
        for (int i = 0; i < 3 && e->ext[i] != ' '; i++) {
            char c = e->ext[i];
            out[n++] = (e->lowercase & 0x10 && c >= 'A' && c <= 'Z') ? c + 32 : c;
        }
    }
    out[n] = '\0';
}

/* The checksum a long name's pieces carry of the 8.3 name they belong
   to: if it does not match, the pieces are left over from something else. */
static uint8_t short_checksum(const struct dir_entry *e) {
    const uint8_t *p = (const uint8_t *)e->name;       /* name[8] then ext[3] */
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++) sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + p[i]);
    return sum;
}

/* Where character `i` (0-12) of a piece is, in bytes from its start: they
   are in three groups, the first at an odd address, so they are read and
   written with memcpy. */
static size_t lfn_place(int i) {
    if (i < 5) return offsetof(struct lfn_entry, name1) + 2 * (size_t)i;
    if (i < 11) return offsetof(struct lfn_entry, name2) + 2 * (size_t)(i - 5);
    return offsetof(struct lfn_entry, name3) + 2 * (size_t)(i - 11);
}

static uint16_t lfn_char(const struct lfn_entry *l, int i) {
    uint16_t c;
    memcpy(&c, (const uint8_t *)l + lfn_place(i), sizeof(c));
    return c;
}

static void lfn_set_char(struct lfn_entry *l, int i, uint16_t c) {
    memcpy((uint8_t *)l + lfn_place(i), &c, sizeof(c));
}

/* Gathers the pieces of a long name while walking a directory. */
struct lfn_state {
    char name[VFS_NAME_MAX];
    int expect;                     /* the order of the next piece, 0: none */
    uint8_t checksum;
    bool usable;                    /* only ASCII, and short enough */
    uint32_t first;                 /* position of its first piece */
};

static void lfn_take(struct lfn_state *s, const struct lfn_entry *l, uint32_t position) {
    int order = l->order & 0x3F;
    if (l->order & LFN_LAST) {
        memset(s->name, 0, sizeof(s->name));
        s->expect = order;
        s->checksum = l->checksum;
        s->usable = order * LFN_CHARS < VFS_NAME_MAX + LFN_CHARS;
        s->first = position;
    } else if (order != s->expect || l->checksum != s->checksum) {
        s->expect = 0;                                  /* out of order: drop it */
        return;
    }
    if (order == 0 || s->expect == 0) {
        s->expect = 0;
        return;
    }
    for (int i = 0; i < LFN_CHARS; i++) {
        uint16_t c = lfn_char(l, i);
        int at = (order - 1) * LFN_CHARS + i;
        if (c == 0x0000 || c == 0xFFFF) break;           /* the end, and padding */
        if (c < 0x20 || c > 0x7E || at >= VFS_NAME_MAX - 1) s->usable = false;
        else s->name[at] = (char)c;
    }
    s->expect = order - 1;
}

/* ---- Walking directories ------------------------------------------------ */

/* What the walk finds for each file: its node (with the long name if it
   has one), its 8.3 name, and where its entries are. */
struct found {
    struct vfs_node node;
    char short_name[13];
    uint32_t position;              /* of the 8.3 entry: sector * 16 + index */
    uint32_t pieces;                /* long-name pieces just before it */
};

static uint32_t entry_cluster(const struct dir_entry *e) {
    return ((uint32_t)e->cluster_high << 16) | e->cluster_low;
}

/* FAT keeps a time (2 bytes) then a date (2 bytes), in local time:
   time = hour << 11 | minute << 5 | seconds / 2
   date = (year - 1980) << 9 | month << 5 | day */
static uint32_t fat_time(const uint8_t *modified) {
    uint16_t time = read16(modified), date = read16(modified + 2);
    if (date == 0) return 0;
    struct date_time t = {
        .year = 1980 + (date >> 9), .month = (date >> 5) & 15, .day = date & 31,
        .hour = time >> 11, .minute = (time >> 5) & 63, .second = (time & 31) * 2,
    };
    return date_to_unix(&t);
}

static void node_from_entry(struct fat_fs *fs, const struct dir_entry *e, uint32_t position,
                            struct vfs_node *out) {
    bool directory = e->attributes & ATTR_DIRECTORY;
    *out = (struct vfs_node){
        .is_directory = directory,
        /* FAT has no permissions: everything looks like rwxr-xr-x
           or rw-r--r--, as Linux shows FAT disks. */
        .mode  = directory ? 0x4000 | 0755 : 0x8000 | 0644,
        .links = 1,
        .mtime = fat_time(e->modified),
        .id    = entry_cluster(e) | ((uint64_t)position << 32),
        .size  = directory ? 0 : e->size,
        .ops   = &fat_ops,
        .fs    = fs,
    };
    format_name(e, out->name);
}

/* Call `fn` for every file and directory in the directory starting at
   `cluster`. Stops early if `fn` returns false. */
static void walk(struct fat_fs *fs, uint32_t cluster,
                 bool (*fn)(const struct found *f, void *context), void *context) {
    uint8_t *buffer = kmalloc(fs->cluster_bytes);
    if (buffer == NULL) return;
    struct lfn_state lfn = { .expect = 0 };
    struct found f;

    for (uint32_t hops = 0; valid_cluster(fs, cluster) && hops <= fs->cluster_count; hops++) {
        uint32_t sector = cluster_to_sector(fs, cluster);
        if (!disk_read(fs, sector, fs->sectors_per_cluster, buffer)) break;
        struct dir_entry *entries = (struct dir_entry *)buffer;
        for (uint32_t i = 0; i < fs->cluster_bytes / sizeof(struct dir_entry); i++) {
            struct dir_entry *e = &entries[i];
            uint32_t position = sector * 16 + i;
            if (e->name[0] == 0x00) { kfree(buffer); return; }      /* no more entries */
            if ((uint8_t)e->name[0] == DELETED) { lfn.expect = 0; continue; }
            if (e->attributes == ATTR_LONG_NAME) {
                lfn_take(&lfn, (const struct lfn_entry *)e, position);
                continue;
            }
            bool has_long = lfn.expect == 0 && lfn.usable && lfn.name[0] != '\0' &&
                            lfn.checksum == short_checksum(e) && lfn.first != 0;
            uint32_t first = lfn.first;
            lfn.first = 0;
            lfn.expect = 0;
            if (e->attributes & ATTR_VOLUME_ID) continue;           /* the disk's label */
            if (e->name[0] == '.') continue;                        /* "." and ".."     */

            node_from_entry(fs, e, position, &f.node);
            memcpy(f.short_name, f.node.name, sizeof(f.short_name));
            f.position = position;
            f.pieces = has_long ? position - first : 0;
            if (has_long) memcpy(f.node.name, lfn.name, VFS_NAME_MAX);
            if (!fn(&f, context)) { kfree(buffer); return; }
        }
        cluster = next_cluster(fs, cluster);
    }
    kfree(buffer);
}

/* A directory's first cluster. In ".." entries, 0 means the root. */
static uint32_t dir_cluster(struct fat_fs *fs, const struct vfs_node *dir) {
    return NODE_CLUSTER(dir) ? NODE_CLUSTER(dir) : fs->root_cluster;
}

/* Compare two names without caring about upper or lower case. */
static bool same_name(const char *a, const char *b, size_t length) {
    for (size_t i = 0; i < length; i++) {
        char x = a[i], y = b[i];
        if (x >= 'a' && x <= 'z') x -= 32;
        if (y >= 'a' && y <= 'z') y -= 32;
        if (x != y) return false;
    }
    return b[length] == '\0';
}

struct search { const char *name; size_t length; struct found *result; bool found; };

/* A file can be named by its long name or by its 8.3 name. */
static bool match(const struct found *f, void *context) {
    struct search *s = context;
    if (same_name(s->name, f->node.name, s->length) || same_name(s->name, f->short_name, s->length)) {
        *s->result = *f;
        s->found = true;
        return false;               /* stop looking */
    }
    return true;
}

static bool find(struct fat_fs *fs, const struct vfs_node *dir, const char *name, size_t length,
                 struct found *out) {
    struct search s = { name, length, out, false };
    walk(fs, dir_cluster(fs, dir), match, &s);
    return s.found;
}

struct listing { vfs_visit visit; void *context; };

static bool list_one(const struct found *f, void *context) {
    struct listing *l = context;
    return l->visit(&f->node, l->context);
}

/* Count the free clusters, unless we know: fat_set keeps the number right
   from then on. */
static bool count_free(struct fat_fs *fs) {
    if (fs->free_clusters != FREE_UNKNOWN) return true;
    uint8_t sector[SECTOR_SIZE];
    uint32_t free = 0;
    for (uint32_t c = 2; c < fs->cluster_count + 2; c++) {
        uint32_t at = c % (SECTOR_SIZE / 4);
        if ((c == 2 || at == 0) && !disk_read(fs, fs->fat_start + c / (SECTOR_SIZE / 4), 1, sector)) return false;
        if ((read32(sector + at * 4) & 0x0FFFFFFF) == FREE_CLUSTER) free++;
    }
    fs->free_clusters = free;
    return true;
}

/* ---- Crash safety (item 40) and the boot check ----------------------------- */

/* Set or clear the boot sector's dirty bit, as Linux does: set while
   changes are in flight, cleared by a sync. fsck.fat and Linux both read it. */
static bool set_dirty_bit(struct fat_fs *fs, bool dirty) {
    uint8_t boot[SECTOR_SIZE];
    if (!disk_read(fs, 0, 1, boot)) return false;
    if (dirty) boot[STATE_OFFSET] |= STATE_DIRTY;
    else boot[STATE_OFFSET] &= ~STATE_DIRTY;
    return disk_write(fs, 0, 1, boot);
}

/* The FSInfo sector: three signatures, and the count of free clusters and
   where to look for one, which save the next mount a walk through the FAT. */
#define FSINFO_LEAD      0x41615252     /* at 0   */
#define FSINFO_STRUCT    0x61417272     /* at 484 */
#define FSINFO_TRAIL     0xAA550000     /* at 508 */
#define FSINFO_FREE      488
#define FSINFO_NEXT      492

static bool fsinfo_load(struct fat_fs *fs, uint8_t *sector) {
    return fs->fsinfo_sector != 0 && fs->fsinfo_sector < fs->fat_start &&
           disk_read(fs, fs->fsinfo_sector, 1, sector) && read32(sector) == FSINFO_LEAD &&
           read32(sector + 484) == FSINFO_STRUCT && read32(sector + 508) == FSINFO_TRAIL;
}

/* At mount, if the file system is clean: believe what it says. */
static void fsinfo_read(struct fat_fs *fs) {
    uint8_t sector[SECTOR_SIZE];
    if (!fsinfo_load(fs, sector)) return;
    uint32_t free = read32(sector + FSINFO_FREE), next = read32(sector + FSINFO_NEXT);
    if (free <= fs->cluster_count) fs->free_clusters = free;    /* else unknown: 0xFFFFFFFF */
    if (valid_cluster(fs, next)) fs->free_hint = next;
}

/* At a sync (item 86): bring it up to date. One without a (good) FSInfo
   sector works as well. */
static bool fsinfo_write(struct fat_fs *fs) {
    uint8_t sector[SECTOR_SIZE];
    if (!fsinfo_load(fs, sector)) return true;
    if (!count_free(fs)) return false;
    write32(sector + FSINFO_FREE, fs->free_clusters);
    write32(sector + FSINFO_NEXT, fs->free_hint);
    return disk_write(fs, fs->fsinfo_sector, 1, sector);
}

static bool begin_change(struct fat_fs *fs) {
    if (fs->read_only || fs->disk->read_only) return false;
    if (!fs->dirty) {
        if (!set_dirty_bit(fs, true) || !blockdev_flush(fs->disk)) return false;
        fs->dirty = true;
    }
    return true;
}

static bool fat_sync(void *instance) {
    struct fat_fs *fs = instance;
    if (fs->read_only || !fs->dirty) return true;
    /* Everything, then the mark. A crash in between leaves the mark, and
       then nobody believes the count. */
    if (!fsinfo_write(fs) || !blockdev_flush(fs->disk)) return false;
    if (!set_dirty_bit(fs, false) || !blockdev_flush(fs->disk)) return false;
    fs->dirty = false;
    return true;
}

static void fat_unmount(void *instance) {
    fat_sync(instance);
    kfree(instance);
}

static bool fat_set(struct fat_fs *fs, uint32_t cluster, uint32_t value);

/* After a crash: walk the whole FAT. An entry that points outside the
   disk can only be a half-written change: end the chain there. Count the
   free clusters too: the FSInfo sector's count is from before the crash.
   Lost chains and cross-links are fsck.fat's job. */
static bool check(struct fat_fs *fs) {
    uint8_t sector[SECTOR_SIZE];
    uint32_t fixed = 0, free = 0, sector_number = 0xFFFFFFFF;
    for (uint32_t c = 2; c < fs->cluster_count + 2; c++) {
        uint32_t offset = c * 4;
        if (offset / SECTOR_SIZE != sector_number) {
            sector_number = offset / SECTOR_SIZE;
            if (!disk_read(fs, fs->fat_start + sector_number, 1, sector)) {
                kprintf("FAT: check: cannot read the FAT\n");
                return false;
            }
        }
        uint32_t value = read32(sector + offset % SECTOR_SIZE) & 0x0FFFFFFF;
        if (value == FREE_CLUSTER) {
            free++;
        } else if (value < END_OF_CHAIN && value != BAD_CLUSTER && !valid_cluster(fs, value)) {
            kprintf("FAT: check: cluster %u points to %u, outside the disk: ending its chain\n", c, value);
            if (!fs->read_only && !fat_set(fs, c, END_MARK)) return false;
            sector_number = 0xFFFFFFFF;               /* read it again */
            fixed++;
        }
    }
    fs->free_clusters = free;
    kprintf("FAT: check: done, %u of %u clusters free, %u fixed\n", free, fs->cluster_count, fixed);
    return true;
}

/* ---- Mounting ------------------------------------------------------------- */

void *fat_open(struct blockdev *disk, bool writable) {
    uint8_t boot[SECTOR_SIZE];
    if (!blockdev_read(disk, 0, 1, boot)) return NULL;

    if (boot[510] != 0x55 || boot[511] != 0xAA || memcmp(boot + 82, "FAT32   ", 8) != 0) {
        kprintf("FAT: %s does not hold a FAT32 file system\n", disk->name);
        return NULL;
    }
    /* The boot sector counts in the file system's own sectors, which are as
       big as the disk's: 512 bytes to 4 KiB (item 88). We count in 512s. */
    uint32_t sector_bytes = read16(boot + 11);
    if (sector_bytes < SECTOR_SIZE || sector_bytes > 4096 || (sector_bytes & (sector_bytes - 1))) {
        kprintf("FAT: %u-byte sectors are not supported\n", sector_bytes);
        return NULL;
    }
    uint32_t scale      = sector_bytes / SECTOR_SIZE;
    uint32_t sectors_per_cluster = boot[13] * scale;
    uint32_t reserved   = read16(boot + 14) * scale;
    uint32_t fat_count  = boot[16];
    uint64_t fat_size   = (uint64_t)read32(boot + 36) * scale;
    uint64_t sectors    = (uint64_t)(read16(boot + 19) ? read16(boot + 19) : read32(boot + 32)) * scale;
    uint64_t data_start = reserved + fat_count * fat_size;
    /* A damaged or hostile boot sector can hold any numbers: check the
       ones the driver divides by or trusts before using them. */
    if (sectors_per_cluster == 0 || (sectors_per_cluster & (sectors_per_cluster - 1)) ||
        sectors_per_cluster > 128 || reserved == 0 || fat_count == 0 || fat_size == 0 ||
        sectors > disk->sectors || sectors > 0xFFFFFFFF || data_start >= sectors) {
        kprintf("FAT: the boot sector of %s is damaged\n", disk->name);
        return NULL;
    }

    struct fat_fs *fs = kmalloc(sizeof(*fs));
    if (fs == NULL) return NULL;
    memset(fs, 0, sizeof(*fs));
    fs->disk = disk;
    fs->read_only = !writable;
    fs->sectors_per_cluster = sectors_per_cluster;
    fs->fat_count     = fat_count;
    fs->fat_size      = (uint32_t)fat_size;
    fs->root_cluster  = read32(boot + 44);
    fs->fsinfo_sector = read16(boot + 48) == 0xFFFF ? 0 : read16(boot + 48) * scale;
    fs->fat_start     = reserved;
    fs->data_start    = (uint32_t)data_start;
    fs->cluster_bytes = sectors_per_cluster * SECTOR_SIZE;
    fs->cluster_count = ((uint32_t)sectors - fs->data_start) / sectors_per_cluster;
    fs->free_hint     = 2;
    fs->free_clusters = FREE_UNKNOWN;
    /* The FAT may have room for fewer clusters than the data area holds. */
    if (fs->cluster_count > fat_size * (SECTOR_SIZE / 4) - 2) {
        fs->cluster_count = (uint32_t)(fat_size * (SECTOR_SIZE / 4) - 2);
    }
    if (!valid_cluster(fs, fs->root_cluster)) {
        kprintf("FAT: the root directory of %s is outside the disk\n", disk->name);
        kfree(fs);
        return NULL;
    }
    char label[12];                               /* bytes 71-81: the volume label */
    memcpy(label, boot + 71, 11);
    label[11] = '\0';
    for (int i = 10; i >= 0 && label[i] == ' '; i--) label[i] = '\0';
    kprintf("FAT: volume %s, %u-byte clusters%s\n", label, fs->cluster_bytes,
            scale > 1 ? ", big sectors" : "");
    /* A node's id has room for sectors below 2^28 (see NODE_ENTRY). */
    if (sectors > 1u << 28) {
        kprintf("FAT: %s is bigger than 128 GiB: mounting it read-only\n", disk->name);
        fs->read_only = true;
    }

    if (boot[STATE_OFFSET] & STATE_DIRTY) {
        kprintf("FAT: %s was not cleanly unmounted: checking it\n", disk->name);
        if (!check(fs)) {
            kprintf("FAT: the check failed: mounting read-only\n");
            fs->read_only = true;
        } else {
            fs->dirty = true;                     /* the next sync clears the bit */
        }
    } else {
        fsinfo_read(fs);
    }
    return fs;
}

/* ---- The VFS operations: reading ---------------------------------------- */

static void fat_root(void *instance, struct vfs_node *out) {
    struct fat_fs *fs = instance;
    *out = (struct vfs_node){ .name = "/", .is_directory = true, .mode = 0x4000 | 0755,
                              .links = 1, .id = fs->root_cluster, .ops = &fat_ops,
                              .fs = fs };          /* no entry */
}

static bool fat_lookup(const struct vfs_node *dir, const char *name, size_t length,
                       struct vfs_node *out) {
    struct fat_fs *fs = dir->fs;
    struct found f;
    if (!find(fs, dir, name, length, &f)) return false;
    *out = f.node;
    return true;
}

static void fat_list(const struct vfs_node *dir, vfs_visit visit, void *context) {
    struct fat_fs *fs = dir->fs;
    struct listing l = { visit, context };
    walk(fs, dir_cluster(fs, dir), list_one, &l);
}

/* Item 2: a node remembers which cluster its last read or write reached
   (vfs_node.hint), so reading a file in order does not walk its chain
   from the start every time: that made reading a big file O(n^2).
   Packed in one 64-bit word: the cluster (28 bits), its index in the file
   (24 bits) and the low 12 bits of free_generation, which says whether
   any chain has been freed since (then the cluster may belong to
   someone else now). */
#define HINT_CLUSTER(h)     ((uint32_t)((h) & 0x0FFFFFFF))
#define HINT_INDEX(h)       ((uint32_t)(((h) >> 28) & 0xFFFFFF))
#define HINT_GENERATION(h)  ((uint32_t)((h) >> 52))

static void save_hint(struct fat_fs *fs, const struct vfs_node *node, uint64_t index, uint32_t cluster) {
    uint64_t hint = 0;
    if (index < (1u << 24) && valid_cluster(fs, cluster)) {
        uint32_t generation = __atomic_load_n(&fs->free_generation, __ATOMIC_RELAXED) & 0xFFF;
        hint = cluster | (index << 28) | ((uint64_t)generation << 52);
    }
    /* The node is the caller's own copy (an open file's); only the hint
       changes, and readers of one open file may race on it, so it is one
       atomic word. */
    __atomic_store_n((uint64_t *)&node->hint, hint, __ATOMIC_RELAXED);
}

/* Where to start walking the chain to reach cluster number `index` of
   the file: from the hint if it is valid and not past `index`. */
static uint32_t start_cluster(struct fat_fs *fs, const struct vfs_node *node, uint32_t first,
                              uint64_t index, uint64_t *at) {
    uint64_t hint = __atomic_load_n(&node->hint, __ATOMIC_RELAXED);
    uint32_t generation = __atomic_load_n(&fs->free_generation, __ATOMIC_RELAXED) & 0xFFF;
    if (hint != 0 && HINT_GENERATION(hint) == generation && HINT_INDEX(hint) <= index &&
        valid_cluster(fs, HINT_CLUSTER(hint))) {
        *at = HINT_INDEX(hint);
        return HINT_CLUSTER(hint);
    }
    *at = 0;
    return first;
}

static int64_t fat_read(const struct vfs_node *file, uint64_t offset,
                        void *buffer, uint64_t length) {
    struct fat_fs *fs = file->fs;
    if (length == 0) return 0;
    uint8_t *cluster_data = kmalloc(fs->cluster_bytes);
    if (cluster_data == NULL) return -1;

    /* Skip the clusters before `offset`: the chain is the only way to find them. */
    uint64_t index = offset / fs->cluster_bytes, at;
    uint32_t cluster = start_cluster(fs, file, NODE_CLUSTER(file), index, &at);
    for (; at < index; at++) cluster = next_cluster(fs, cluster);

    uint8_t *out = buffer;
    uint64_t done = 0;
    uint32_t last = cluster;
    while (done < length) {
        if (!valid_cluster(fs, cluster) ||
            !disk_read(fs, cluster_to_sector(fs, cluster), fs->sectors_per_cluster, cluster_data)) {
            kfree(cluster_data);
            return -1;
        }
        uint64_t start = (offset + done) % fs->cluster_bytes;   /* only the first cluster */
        uint64_t chunk = fs->cluster_bytes - start;
        if (chunk > length - done) chunk = length - done;
        memcpy(out + done, cluster_data + start, chunk);
        done += chunk;
        last = cluster;
        if (done < length) {
            cluster = next_cluster(fs, cluster);
            index++;
        }
    }
    kfree(cluster_data);
    save_hint(fs, file, index, last);
    return done;
}

static bool strchr_simple(const char *set, char c) {
    for (; *set; set++) if (*set == c) return true;
    return false;
}

/* ---- Writing ---------------------------------------------------------------
   A name that fits 8.3 (up to 8 characters, a dot, up to 3, all of one
   case in each part) is stored as one 8.3 entry, as DOS made them; a name
   in lower case keeps its case through the flags Windows NT added
   (byte 12). Any other name gets long-name pieces (VFAT, item 12) and a
   made-up 8.3 alias such as LONGNA~1.TXT. */

/* Set a FAT entry, in every copy of the FAT. */
static bool fat_set(struct fat_fs *fs, uint32_t cluster, uint32_t value) {
    if (!valid_cluster(fs, cluster)) return false;
    uint8_t sector[SECTOR_SIZE];
    uint32_t offset = cluster * 4;
    bool was_free = false;
    for (uint32_t copy = 0; copy < fs->fat_count; copy++) {
        uint32_t lba = fs->fat_start + copy * fs->fat_size + offset / SECTOR_SIZE;
        if (!disk_read(fs, lba, 1, sector)) return false;
        uint8_t *p = sector + offset % SECTOR_SIZE;
        if (copy == 0) was_free = (read32(p) & 0x0FFFFFFF) == FREE_CLUSTER;
        write32(p, (read32(p) & 0xF0000000) | (value & 0x0FFFFFFF));   /* keep the top 4 bits */
        if (!disk_write(fs, lba, 1, sector)) return false;
    }
    if (fs->free_clusters != FREE_UNKNOWN) {
        if (was_free && value != FREE_CLUSTER) fs->free_clusters--;
        if (!was_free && value == FREE_CLUSTER) fs->free_clusters++;
    }
    return true;
}

/* Take a free cluster, mark it as the last of its chain, and link it after
   `previous` (0: it starts a new chain). Its contents are zeroed if `zero`.
   Returns it, or 0 if the disk is full. */
static uint32_t alloc_cluster(struct fat_fs *fs, uint32_t previous, bool zero) {
    /* Right after `previous` if that is free, so files stay in one run. */
    uint32_t from = previous && valid_cluster(fs, previous + 1) ? previous + 1 : fs->free_hint;
    for (uint32_t n = 0; n < fs->cluster_count; n++) {
        uint32_t c = 2 + (from - 2 + n) % fs->cluster_count;
        if (next_cluster(fs, c) != FREE_CLUSTER) continue;
        if (!fat_set(fs, c, END_MARK)) return 0;
        if (previous && !fat_set(fs, previous, c)) return 0;
        fs->free_hint = c + 1 < fs->cluster_count + 2 ? c + 1 : 2;
        if (zero) {
            uint8_t *buffer = kmalloc(fs->cluster_bytes);
            if (buffer == NULL) return 0;
            memset(buffer, 0, fs->cluster_bytes);
            bool ok = disk_write(fs, cluster_to_sector(fs, c), fs->sectors_per_cluster, buffer);
            kfree(buffer);
            if (!ok) return 0;
        }
        return c;
    }
    return 0;
}

/* Give a whole chain back. */
static void free_chain(struct fat_fs *fs, uint32_t cluster) {
    __atomic_add_fetch(&fs->free_generation, 1, __ATOMIC_RELAXED);
    for (uint32_t hops = 0; valid_cluster(fs, cluster) && hops <= fs->cluster_count; hops++) {
        uint32_t next = next_cluster(fs, cluster);
        fat_set(fs, cluster, FREE_CLUSTER);
        uint64_t start;
        struct blockdev *whole = blockdev_disk(fs->disk, &start);
        bcache_unmap_blocks(whole, start + cluster_to_sector(fs, cluster), fs->sectors_per_cluster);  /* item 83 */
        if (cluster < fs->free_hint) fs->free_hint = cluster;
        cluster = next;
    }
}

/* Read or write the directory entry at `position` (sector * 16 + index). */
static bool entry_read(struct fat_fs *fs, uint32_t position, struct dir_entry *e) {
    uint8_t sector[SECTOR_SIZE];
    if (!disk_read(fs, position / 16, 1, sector)) return false;
    memcpy(e, sector + (position % 16) * 32, 32);
    return true;
}

static bool entry_write(struct fat_fs *fs, uint32_t position, const struct dir_entry *e) {
    uint8_t sector[SECTOR_SIZE];
    if (!disk_read(fs, position / 16, 1, sector)) return false;
    memcpy(sector + (position % 16) * 32, e, 32);
    return disk_write(fs, position / 16, 1, sector);
}

static void set_cluster(struct dir_entry *e, uint32_t cluster) {
    e->cluster_high = cluster >> 16;
    e->cluster_low = cluster & 0xFFFF;
}

/* Now, as FAT stores it: time (2 bytes) then date (2 bytes). */
static void fat_now(uint8_t *out) {
    struct date_time t;
    rtc_read(&t);
    uint16_t time = t.hour << 11 | t.minute << 5 | t.second / 2;
    uint16_t date = (t.year - 1980) << 9 | t.month << 5 | t.day;
    out[0] = time; out[1] = time >> 8; out[2] = date; out[3] = date >> 8;
}

/* Characters an 8.3 name may hold (besides letters and digits). */
#define SHORT_EXTRA "!#$%&'()-@^_`{}~"

/* Turn a name into an 8.3 entry name. False if it does not fit, or if it
   would not show as typed (mixed case in one part): then it needs a long
   name. */
static bool make_short_name(const char *name, size_t length, struct dir_entry *e) {
    memset(e->name, ' ', 8);
    memset(e->ext, ' ', 3);
    e->lowercase = 0;
    size_t dot = length;
    for (size_t i = 0; i < length; i++) if (name[i] == '.') dot = i;
    if (dot == 0 || dot > 8 || (dot < length && length - dot - 1 > 3) ||
        (dot < length && length - dot - 1 == 0)) {
        return false;
    }
    bool lower[2] = { false, false }, upper[2] = { false, false };
    for (size_t i = 0; i < length; i++) {
        if (i == dot) continue;
        char c = name[i];
        int part = i > dot;
        if (c >= 'a' && c <= 'z') { lower[part] = true; c -= 32; }
        else if (c >= 'A' && c <= 'Z') upper[part] = true;
        else if (!((c >= '0' && c <= '9') || strchr_simple(SHORT_EXTRA, c))) return false;
        if (part == 0) e->name[i] = c;
        else e->ext[i - dot - 1] = c;
    }
    if ((lower[0] && upper[0]) || (lower[1] && upper[1])) return false;
    /* All lower case: say so, and it shows as typed. */
    if (lower[0]) e->lowercase |= 0x08;
    if (lower[1]) e->lowercase |= 0x10;
    return true;
}

/* Can `name` be a long name? Printable ASCII, without the few characters
   FAT forbids, and not only dots and spaces. */
static bool long_name_ok(const char *name, size_t length) {
    bool something = false;
    for (size_t i = 0; i < length; i++) {
        char c = name[i];
        if (c < 0x20 || c > 0x7E || strchr_simple("\"*/:<>?\\|", c)) return false;
        if (c != '.' && c != ' ') something = true;
    }
    return something && length < VFS_NAME_MAX;
}

/* Does directory `cluster` hold an entry whose 8.3 name is `e`'s? */
struct short_search { const char *name; bool found; };

static bool short_taken(const struct found *f, void *context) {
    struct short_search *s = context;
    if (same_name(s->name, f->short_name, strlen(s->name))) {
        s->found = true;
        return false;
    }
    return true;
}

/* Make the 8.3 alias for a long name, as Windows does: up to 6 of its
   characters in upper case, "~N", and up to 3 of its extension, with an
   N that no other file in the directory uses. */
static bool make_alias(struct fat_fs *fs, uint32_t dir, const char *name, size_t length,
                       struct dir_entry *e) {
    memset(e->name, ' ', 8);
    memset(e->ext, ' ', 3);
    e->lowercase = 0;
    size_t dot = length;
    for (size_t i = length; i > 0; i--) if (name[i - 1] == '.') { dot = i - 1; break; }
    char base[8], ext[3];
    size_t base_length = 0, ext_length = 0;
    for (size_t i = 0; i < dot && base_length < 6; i++) {
        char c = name[i];
        if (c == ' ' || c == '.') continue;
        if (c >= 'a' && c <= 'z') c -= 32;
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr_simple(SHORT_EXTRA, c))) c = '_';
        base[base_length++] = c;
    }
    for (size_t i = dot + 1; i < length && ext_length < 3; i++) {
        char c = name[i];
        if (c == ' ') continue;
        if (c >= 'a' && c <= 'z') c -= 32;
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr_simple(SHORT_EXTRA, c))) c = '_';
        ext[ext_length++] = c;
    }
    if (base_length == 0) base[base_length++] = '_';
    memcpy(e->ext, ext, ext_length);
    for (uint32_t n = 1; n < 1000000; n++) {
        char tail[8];
        int tail_length = 0;
        for (uint32_t v = n; v > 0; v /= 10) tail[tail_length++] = (char)('0' + v % 10);
        size_t keep = base_length;
        if (keep > 7 - (size_t)tail_length) keep = 7 - (size_t)tail_length;
        memset(e->name, ' ', 8);
        memcpy(e->name, base, keep);
        e->name[keep] = '~';
        for (int i = 0; i < tail_length; i++) e->name[keep + 1 + i] = tail[tail_length - 1 - i];
        char text[13];
        format_name(e, text);
        struct short_search s = { text, false };
        walk(fs, dir, short_taken, &s);
        if (!s.found) return true;
    }
    return false;
}

/* Put `count` entries (long-name pieces, then the 8.3 entry last) in the
   directory starting at `cluster`, side by side in one cluster: in free
   or deleted slots, or in a new cluster on the end. Returns the position
   of the last one (the 8.3 entry), or 0. */
static uint32_t add_entries(struct fat_fs *fs, uint32_t cluster, const struct dir_entry *entries,
                            uint32_t count) {
    uint32_t per_cluster = fs->cluster_bytes / 32;
    if (count == 0 || count > per_cluster) return 0;
    uint8_t *buffer = kmalloc(fs->cluster_bytes);
    if (buffer == NULL) return 0;
    uint32_t last = cluster;
    for (uint32_t hops = 0; valid_cluster(fs, cluster) && hops <= fs->cluster_count; hops++) {
        uint32_t sector = cluster_to_sector(fs, cluster);
        if (!disk_read(fs, sector, fs->sectors_per_cluster, buffer)) break;
        uint32_t run = 0;
        for (uint32_t i = 0; i < per_cluster; i++) {
            uint8_t first = buffer[i * 32];
            run = (first == 0x00 || first == DELETED) ? run + 1 : 0;
            if (run == count) {
                uint32_t start = i + 1 - count;
                memcpy(buffer + start * 32, entries, count * 32);
                bool ok = disk_write(fs, sector, fs->sectors_per_cluster, buffer);
                kfree(buffer);
                return ok ? sector * 16 + i : 0;
            }
        }
        last = cluster;
        cluster = next_cluster(fs, cluster);
    }
    kfree(buffer);
    /* Full: grow the directory by a zeroed cluster. */
    uint32_t fresh = alloc_cluster(fs, last, true);
    if (fresh == 0) return 0;
    uint32_t position = cluster_to_sector(fs, fresh) * 16;
    for (uint32_t i = 0; i < count; i++) {
        if (!entry_write(fs, position + i, &entries[i])) return 0;
    }
    return position + count - 1;
}

/* Give `e` (its cluster, size and times filled in) the name `name` in
   directory `dir`, with long-name pieces if it needs them, and write it.
   Returns the 8.3 entry's position, or 0. */
static uint32_t add_named(struct fat_fs *fs, uint32_t dir, const char *name, size_t length,
                          struct dir_entry *e) {
    struct dir_entry entries[VFS_NAME_MAX / LFN_CHARS + 2];
    if (make_short_name(name, length, e)) {
        return add_entries(fs, dir, e, 1);
    }
    if (!long_name_ok(name, length) || !make_alias(fs, dir, name, length, e)) return 0;
    uint32_t pieces = (uint32_t)(length + LFN_CHARS - 1) / LFN_CHARS;
    uint8_t checksum = short_checksum(e);
    for (uint32_t p = 0; p < pieces; p++) {
        /* entries[0] is the last piece; the piece just before the 8.3
           entry is piece 1, with the first 13 characters. */
        uint32_t order = pieces - p;
        struct lfn_entry *l = (struct lfn_entry *)&entries[p];
        memset(l, 0, sizeof(*l));
        l->order = (uint8_t)(order | (p == 0 ? LFN_LAST : 0));
        l->attributes = ATTR_LONG_NAME;
        l->checksum = checksum;
        for (int i = 0; i < LFN_CHARS; i++) {
            size_t at = (order - 1) * LFN_CHARS + i;
            uint16_t c = at < length ? (uint8_t)name[at] : at == length ? 0x0000 : 0xFFFF;
            lfn_set_char(l, i, c);
        }
    }
    entries[pieces] = *e;
    return add_entries(fs, dir, entries, pieces + 1);
}

/* Mark the entry at `position` deleted, and the long-name pieces before it. */
static bool delete_entry(struct fat_fs *fs, uint32_t position) {
    struct dir_entry e;
    if (!entry_read(fs, position, &e)) return false;
    uint8_t checksum = short_checksum(&e);
    e.name[0] = (char)DELETED;
    if (!entry_write(fs, position, &e)) return false;
    /* The pieces sit just before it, in the same cluster. */
    uint32_t cluster_first = cluster_to_sector(fs,
        2 + (position / 16 - fs->data_start) / fs->sectors_per_cluster) * 16;
    while (position > cluster_first) {
        position--;
        struct lfn_entry *l = (struct lfn_entry *)&e;
        if (!entry_read(fs, position, &e) || e.attributes != ATTR_LONG_NAME ||
            (uint8_t)e.name[0] == DELETED || l->checksum != checksum) {
            break;
        }
        bool last_piece = l->order & LFN_LAST;
        e.name[0] = (char)DELETED;
        entry_write(fs, position, &e);
        if (last_piece) break;
    }
    return true;
}

static bool fat_create(const struct vfs_node *dir, const char *name, size_t length,
                       bool directory, struct vfs_node *out) {
    struct fat_fs *fs = dir->fs;
    if (!begin_change(fs)) return false;
    struct dir_entry e;
    memset(&e, 0, sizeof(e));
    e.attributes = directory ? ATTR_DIRECTORY : ATTR_ARCHIVE;
    fat_now(e.modified);
    memcpy(e.created + 3, e.modified, 4);         /* created: time, then date */
    uint32_t parent = dir_cluster(fs, dir);
    if (directory) {
        /* A directory starts with "." (itself) and ".." (its parent; 0 for the root). */
        uint32_t c = alloc_cluster(fs, 0, true);
        if (c == 0) return false;
        set_cluster(&e, c);
        struct dir_entry dot = e, dotdot;
        memcpy(dot.name, ".       ", 8);
        memcpy(dot.ext, "   ", 3);
        dot.lowercase = 0;
        dotdot = dot;
        dotdot.name[1] = '.';
        set_cluster(&dotdot, parent == fs->root_cluster ? 0 : parent);
        uint32_t base = cluster_to_sector(fs, c) * 16;
        if (!entry_write(fs, base, &dot) || !entry_write(fs, base + 1, &dotdot)) {
            free_chain(fs, c);
            return false;
        }
    }
    uint32_t position = add_named(fs, parent, name, length, &e);
    if (position == 0) {
        if (directory) free_chain(fs, entry_cluster(&e));
        return false;
    }
    node_from_entry(fs, &e, position, out);
    memcpy(out->name, name, length);              /* as typed, long or short */
    out->name[length] = '\0';
    return true;
}

/* The part of a write before the data moves: find (or make) the cluster
   that `offset` falls in, number `index` of the file. *first: the file's
   first cluster, given to `e` if it had none yet. *fresh: what we return
   is new, and holds nothing yet. 0 if the disk is full. fs->meta is held. */
static uint32_t cluster_for_write(struct fat_fs *fs, const struct vfs_node *file, struct dir_entry *e,
                                  uint64_t offset, uint32_t *first, bool *fresh) {
    uint64_t index = offset / fs->cluster_bytes, at = 0;
    uint32_t cluster;
    *fresh = false;
    *first = entry_cluster(e);
    if (*first < 2) {
        /* Zeroed if the write starts past it: then nobody overwrites it. */
        *first = alloc_cluster(fs, 0, index > 0);
        *fresh = index == 0;
        if (*first == 0) return 0;
        set_cluster(e, *first);
        cluster = *first;
    } else {
        cluster = start_cluster(fs, file, *first, index, &at);   /* item 2 */
    }
    for (; at < index; at++) {
        uint32_t next = next_cluster(fs, cluster);
        if (next >= END_OF_CHAIN || next == FREE_CLUSTER) {
            next = alloc_cluster(fs, cluster, true);  /* a gap: zeroes, as the reader will see */
            if (next == 0) return 0;
        }
        cluster = next;
    }
    return cluster;
}

/* Nothing else reads or changes this file meanwhile (the VFS sees to that:
   fat_file_key), but other files may be written: fs->meta. */
static int64_t fat_write(struct vfs_node *file, uint64_t offset, const void *buffer,
                         uint64_t length) {
    struct fat_fs *fs = file->fs;
    struct dir_entry e;
    uint32_t position = NODE_ENTRY(file);
    mutex_lock(&fs->meta);
    bool ok = begin_change(fs) && position != 0 && entry_read(fs, position, &e) &&
              (uint8_t)e.name[0] != DELETED;      /* renamed or removed while it was open */
    if (ok && offset == VFS_APPEND) offset = e.size;
    if (!ok || offset > 0xFFFFFFFFull || length > 0xFFFFFFFFull - offset) {   /* FAT files stop at 4 GiB */
        mutex_unlock(&fs->meta);
        return -1;
    }
    if (length == 0) {
        mutex_unlock(&fs->meta);
        return 0;
    }
    uint32_t first;
    bool fresh;
    uint64_t index = offset / fs->cluster_bytes;
    uint32_t cluster = cluster_for_write(fs, file, &e, offset, &first, &fresh);
    mutex_unlock(&fs->meta);

    uint8_t *data = kmalloc(fs->cluster_bytes);
    ok = cluster != 0 && data != NULL;
    const uint8_t *in = buffer;
    uint64_t done = 0;
    while (ok && done < length) {
        uint64_t start = (offset + done) % fs->cluster_bytes;
        uint64_t chunk = fs->cluster_bytes - start;
        if (chunk > length - done) chunk = length - done;
        uint32_t lba = cluster_to_sector(fs, cluster);
        if (chunk == fs->cluster_bytes) {
            /* A whole cluster: straight from the caller's buffer. */
            ok = disk_write(fs, lba, fs->sectors_per_cluster, in + done);
        } else {
            /* Part of one: read the rest of it first (or zeroes, if new). */
            if (fresh) memset(data, 0, fs->cluster_bytes);
            else ok = disk_read(fs, lba, fs->sectors_per_cluster, data);
            if (ok) {
                memcpy(data + start, in + done, chunk);
                ok = disk_write(fs, lba, fs->sectors_per_cluster, data);
            }
        }
        done += chunk;
        if (ok && done < length) {
            uint32_t next = next_cluster(fs, cluster);
            fresh = next >= END_OF_CHAIN || next == FREE_CLUSTER;
            if (fresh) {
                mutex_lock(&fs->meta);
                next = alloc_cluster(fs, cluster, false);
                mutex_unlock(&fs->meta);
                ok = next != 0;
            }
            cluster = next;
            index++;
        }
    }
    kfree(data);

    /* On failure, keep what was allocated (it is in the chain) and record
       it, so no cluster is lost; the size says how much is valid. */
    if (ok) {
        if (offset + length > e.size) e.size = (uint32_t)(offset + length);
        fat_now(e.modified);
        e.attributes |= ATTR_ARCHIVE;
    }
    mutex_lock(&fs->meta);
    bool written = entry_write(fs, position, &e);
    mutex_unlock(&fs->meta);
    if (!ok || !written) return -1;
    file->size = e.size;
    file->id = first | ((uint64_t)position << 32);
    file->mtime = fat_time(e.modified);
    save_hint(fs, file, index, cluster);
    return (int64_t)length;
}

/* Item 83: a page of a file, if it lies in one block of the cache. */
static bool fat_map_page(const struct vfs_node *file, uint64_t offset, bool shared, struct vfs_page *out) {
    struct fat_fs *fs = file->fs;
    struct dir_entry e;
    uint32_t position = NODE_ENTRY(file);
    if (position == 0 || !entry_read(fs, position, &e) || (uint8_t)e.name[0] == DELETED || offset >= e.size) return false;
    uint64_t valid = e.size - offset;
    if (valid > BCACHE_BLOCK_SIZE) valid = BCACHE_BLOCK_SIZE;
    if (!shared && valid < BCACHE_BLOCK_SIZE) return false;
    uint64_t index = offset / fs->cluster_bytes, at;
    uint32_t cluster = start_cluster(fs, file, entry_cluster(&e), index, &at);
    for (; at < index; at++) cluster = next_cluster(fs, cluster);
    if (!valid_cluster(fs, cluster)) return false;
    save_hint(fs, file, index, cluster);
    uint64_t start;
    out->disk = blockdev_disk(fs->disk, &start);
    out->lba = start + cluster_to_sector(fs, cluster) + offset % fs->cluster_bytes / SECTOR_SIZE;
    for (uint32_t bytes = fs->cluster_bytes; bytes < BCACHE_BLOCK_SIZE; bytes += fs->cluster_bytes) {
        if (next_cluster(fs, cluster) != cluster + 1) return false;
        cluster++;
    }
    out->frame = bcache_map(out->disk, out->lba, shared, (uint32_t)valid);
    return out->frame != 0;
}

static bool fat_page_written(const struct vfs_node *file, uint64_t offset, const struct vfs_page *page) {
    struct fat_fs *fs = file->fs;
    struct dir_entry e;
    uint32_t position = NODE_ENTRY(file);
    mutex_lock(&fs->meta);
    bool ok = begin_change(fs) && position != 0 && entry_read(fs, position, &e) &&
              (uint8_t)e.name[0] != DELETED && offset < e.size;
    if (ok) {
        uint64_t valid = e.size - offset;                       /* it may have grown */
        if (valid > BCACHE_BLOCK_SIZE) valid = BCACHE_BLOCK_SIZE;
        ok = bcache_mapped_written(page->disk, page->lba, page->frame, (uint32_t)valid);
    }
    if (ok) {
        fat_now(e.modified);
        e.attributes |= ATTR_ARCHIVE;
        ok = entry_write(fs, position, &e);
    }
    mutex_unlock(&fs->meta);
    return ok;
}

/* What tells one file from another (vfs_ops.file_key): not its first
   cluster, which an empty file gets with its first write. */
static uint64_t fat_file_key(const struct vfs_node *file) {
    return NODE_ENTRY(file);
}

static bool fat_truncate(struct vfs_node *file) {
    struct fat_fs *fs = file->fs;
    struct dir_entry e;
    uint32_t position = NODE_ENTRY(file);
    if (!begin_change(fs)) return false;
    if (position == 0 || !entry_read(fs, position, &e)) return false;
    free_chain(fs, entry_cluster(&e));
    set_cluster(&e, 0);
    e.size = 0;
    fat_now(e.modified);
    if (!entry_write(fs, position, &e)) return false;
    file->size = 0;
    file->id = (uint64_t)position << 32;
    file->hint = 0;
    return true;
}

static bool has_entries(const struct found *f, void *context) {
    (void)f;
    *(bool *)context = true;
    return false;
}

static bool fat_remove(const struct vfs_node *dir, const char *name, size_t length) {
    struct fat_fs *fs = dir->fs;
    if (!begin_change(fs)) return false;
    struct found f;
    if (!find(fs, dir, name, length, &f)) return false;
    if (f.node.is_directory) {
        bool full = false;
        walk(fs, dir_cluster(fs, &f.node), has_entries, &full);
        if (full) return false;                 /* only empty directories */
    }
    if (!delete_entry(fs, f.position)) return false;
    free_chain(fs, NODE_CLUSTER(&f.node));
    return true;
}

static bool fat_rename(const struct vfs_node *from, const char *name, size_t length,
                       const struct vfs_node *to, const char *new_name, size_t new_length) {
    struct fat_fs *fs = from->fs;
    if (!begin_change(fs)) return false;
    struct found f;
    struct dir_entry e, renamed;
    if (!find(fs, from, name, length, &f) || !entry_read(fs, f.position, &e)) return false;
    renamed = e;
    /* The new entry first: if the disk fails in between, the file has two
       names rather than none. */
    if (add_named(fs, dir_cluster(fs, to), new_name, new_length, &renamed) == 0) return false;
    if (!delete_entry(fs, f.position)) return false;
    /* A directory that moved: its ".." must point to its new parent. */
    if (f.node.is_directory && dir_cluster(fs, from) != dir_cluster(fs, to)) {
        struct dir_entry dotdot;
        uint32_t position = cluster_to_sector(fs, NODE_CLUSTER(&f.node)) * 16 + 1;
        if (entry_read(fs, position, &dotdot) && dotdot.name[0] == '.' && dotdot.name[1] == '.') {
            uint32_t parent = dir_cluster(fs, to);
            set_cluster(&dotdot, parent == fs->root_cluster ? 0 : parent);
            entry_write(fs, position, &dotdot);
        }
    }
    return true;
}

static bool fat_usage(void *instance, struct vfs_usage *out) {
    struct fat_fs *fs = instance;
    mutex_lock(&fs->meta);
    bool ok = count_free(fs);
    out->free = fs->free_clusters;
    mutex_unlock(&fs->meta);
    if (!ok) return false;
    out->block_size = fs->cluster_bytes;
    out->blocks = fs->cluster_count;
    out->read_only = fs->read_only || blockdev_disk(fs->disk, &(uint64_t){ 0 })->read_only;
    return true;
}

const struct vfs_ops fat_ops = {
    .type     = "fat32",
    .root     = fat_root,
    .lookup   = fat_lookup,
    .list     = fat_list,
    .read     = fat_read,
    .create   = fat_create,
    .write    = fat_write,
    .truncate = fat_truncate,
    .remove   = fat_remove,
    .rename   = fat_rename,
    .sync     = fat_sync,
    .unmount  = fat_unmount,
    .usage    = fat_usage,
    .map_page = fat_map_page,
    .page_written = fat_page_written,
    .file_key = fat_file_key,
    .shared_reads = true,       /* reads use kmalloc buffers; hints are atomic */
};
