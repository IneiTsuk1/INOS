#include "fat.h"
#include "ata.h"
#include "heap.h"
#include "print.h"
#include "string.h"
#include "rtc.h"

/* Which ATA drive holds the file system. */
static int drive;

/* Where things are on the disk, worked out from the boot sector. */
static uint32_t sectors_per_cluster;
static uint32_t fat_start;          /* first sector of the first FAT        */
static uint32_t data_start;         /* first sector of cluster 2            */
static uint32_t root_cluster;       /* first cluster of the root directory  */
static uint32_t cluster_bytes;
static uint32_t fat_count, fat_size;/* how many FATs (kept the same), and their length */
static uint32_t cluster_count;      /* clusters 2 .. cluster_count + 1 exist */
static uint32_t fsinfo_sector;      /* the FSInfo sector, which counts free clusters */
static uint32_t free_hint = 2;      /* where to start looking for a free cluster */
static bool fsinfo_cleared;

/* A node's id: its first cluster (low 32 bits), and where its directory
   entry is (high 32 bits: sector * 16 + index), so that writes can update
   its size there. The root directory has no entry: 0. */
#define NODE_CLUSTER(node) ((uint32_t)(node)->id)
#define NODE_ENTRY(node)   ((uint32_t)((node)->id >> 32))

#define END_OF_CHAIN   0x0FFFFFF8   /* FAT values from here up mean "last cluster" */
#define ATTR_DIRECTORY 0x10
#define ATTR_VOLUME_ID 0x08
#define ATTR_ARCHIVE   0x20         /* "changed since the last backup": new files have it */
#define ATTR_LONG_NAME 0x0F         /* a piece of a long file name: skip it */
#define FREE_CLUSTER   0
#define END_MARK       0x0FFFFFFF   /* what we write for "last cluster" */
#define DELETED        0xE5         /* first name byte of a deleted entry */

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

static uint16_t read16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t read32(const uint8_t *p) { return read16(p) | ((uint32_t)read16(p + 2) << 16); }

bool fat_init(int disk) {
    drive = disk;
    uint8_t boot[SECTOR_SIZE];
    if (!ata_read(drive, 0, 1, boot)) return false;

    if (boot[510] != 0x55 || boot[511] != 0xAA || memcmp(boot + 82, "FAT32   ", 8) != 0) {
        kprintf("FAT: the disk does not hold a FAT32 file system\n");
        return false;
    }
    if (read16(boot + 11) != SECTOR_SIZE) {
        kprintf("FAT: only 512-byte sectors are supported\n");
        return false;
    }
    sectors_per_cluster = boot[13];
    uint32_t reserved   = read16(boot + 14);
    fat_count           = boot[16];
    fat_size            = read32(boot + 36);
    root_cluster        = read32(boot + 44);
    fsinfo_sector       = read16(boot + 48);
    uint32_t sectors    = read16(boot + 19) ? read16(boot + 19) : read32(boot + 32);

    fat_start     = reserved;
    data_start    = reserved + fat_count * fat_size;
    cluster_bytes = sectors_per_cluster * SECTOR_SIZE;
    cluster_count = (sectors - data_start) / sectors_per_cluster;
    /* The FAT may have room for fewer clusters than the data area holds. */
    if (cluster_count > fat_size * (SECTOR_SIZE / 4) - 2) cluster_count = fat_size * (SECTOR_SIZE / 4) - 2;
    char label[12];                               /* bytes 71-81: the volume label */
    memcpy(label, boot + 71, 11);
    label[11] = '\0';
    for (int i = 10; i >= 0 && label[i] == ' '; i--) label[i] = '\0';
    kprintf("FAT: volume %s, %u-byte clusters\n", label, cluster_bytes);
    return true;
}

static uint32_t cluster_to_sector(uint32_t cluster) {
    return data_start + (cluster - 2) * sectors_per_cluster;
}

/* Look up the cluster that follows `cluster` in the file allocation table.
   (The block cache keeps the FAT's sectors, so this is a memory read.) */
static uint32_t next_cluster(uint32_t cluster) {
    uint8_t sector[SECTOR_SIZE];
    uint32_t offset = cluster * 4;                /* 4 bytes per FAT32 entry */
    if (!ata_read(drive, fat_start + offset / SECTOR_SIZE, 1, sector)) return END_OF_CHAIN;
    return read32(sector + offset % SECTOR_SIZE) & 0x0FFFFFFF;   /* top 4 bits are reserved */
}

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

/* Call `visit` for every file and directory in the directory starting at `cluster`.
   Stops early if `visit` returns false. */
static void for_each_entry(uint32_t cluster, vfs_visit visit, void *context);
static uint32_t entry_cluster(const struct dir_entry *e) {
    return ((uint32_t)e->cluster_high << 16) | e->cluster_low;
}

static void for_each_entry(uint32_t cluster, vfs_visit visit, void *context) {
    uint8_t *buffer = kmalloc(cluster_bytes);
    if (buffer == NULL) return;

    while (cluster >= 2 && cluster < END_OF_CHAIN) {
        if (!ata_read(drive, cluster_to_sector(cluster), sectors_per_cluster, buffer)) break;
        struct dir_entry *entries = (struct dir_entry *)buffer;
        for (uint32_t i = 0; i < cluster_bytes / sizeof(struct dir_entry); i++) {
            struct dir_entry *e = &entries[i];
            if (e->name[0] == 0x00) { kfree(buffer); return; }      /* no more entries */
            if ((uint8_t)e->name[0] == 0xE5) continue;              /* deleted          */
            if (e->attributes == ATTR_LONG_NAME) continue;          /* long-name piece  */
            if (e->attributes & ATTR_VOLUME_ID) continue;           /* the disk's label */
            if (e->name[0] == '.') continue;                        /* "." and ".."     */

            bool directory = e->attributes & ATTR_DIRECTORY;
            struct vfs_node entry = {
                .is_directory = directory,
                /* FAT has no permissions: everything looks like rwxr-xr-x
                   or rw-r--r--, as Linux shows FAT disks. */
                .mode         = directory ? 0x4000 | 0755 : 0x8000 | 0644,
                .links        = 1,
                .mtime        = fat_time(e->modified),
                .id           = entry_cluster(e) |
                                ((uint64_t)(cluster_to_sector(cluster) * 16 + i) << 32),
                .size         = e->size,
                .ops          = &fat_ops,
            };
            format_name(e, entry.name);
            if (!visit(&entry, context)) { kfree(buffer); return; }
        }
        cluster = next_cluster(cluster);
    }
    kfree(buffer);
}

/* A directory's first cluster. In ".." entries, 0 means the root. */
static uint32_t dir_cluster(const struct vfs_node *dir) {
    return NODE_CLUSTER(dir) ? NODE_CLUSTER(dir) : root_cluster;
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

struct search { const char *name; size_t length; struct vfs_node *result; bool found; };

static bool match(const struct vfs_node *entry, void *context) {
    struct search *s = context;
    if (same_name(s->name, entry->name, s->length)) {
        *s->result = *entry;
        s->found = true;
        return false;               /* stop looking */
    }
    return true;
}

/* ---- The VFS operations ------------------------------------------------- */

static void fat_root(struct vfs_node *out) {
    *out = (struct vfs_node){ .name = "/", .is_directory = true, .mode = 0x4000 | 0755,
                              .links = 1, .id = root_cluster, .ops = &fat_ops };   /* no entry */
}

static bool fat_lookup(const struct vfs_node *dir, const char *name, size_t length,
                       struct vfs_node *out) {
    struct search s = { name, length, out, false };
    for_each_entry(dir_cluster(dir), match, &s);
    return s.found;
}

static void fat_list(const struct vfs_node *dir, vfs_visit visit, void *context) {
    for_each_entry(dir_cluster(dir), visit, context);
}

static int64_t fat_read(const struct vfs_node *file, uint64_t offset,
                        void *buffer, uint64_t length) {
    uint8_t *cluster_data = kmalloc(cluster_bytes);
    if (cluster_data == NULL) return -1;

    /* Skip the clusters before `offset`: the chain is the only way to find them. */
    uint32_t cluster = NODE_CLUSTER(file);
    for (uint64_t skip = offset / cluster_bytes; skip > 0; skip--) {
        cluster = next_cluster(cluster);
    }

    uint8_t *out = buffer;
    uint64_t done = 0;
    while (done < length) {
        if (cluster < 2 || cluster >= END_OF_CHAIN ||
            !ata_read(drive, cluster_to_sector(cluster), sectors_per_cluster, cluster_data)) {
            kfree(cluster_data);
            return -1;
        }
        uint64_t start = (offset + done) % cluster_bytes;   /* only the first cluster */
        uint64_t chunk = cluster_bytes - start;
        if (chunk > length - done) chunk = length - done;
        memcpy(out + done, cluster_data + start, chunk);
        done += chunk;
        cluster = next_cluster(cluster);
    }
    kfree(cluster_data);
    return done;
}

static bool strchr_simple(const char *set, char c) {
    for (; *set; set++) if (*set == c) return true;
    return false;
}

/* ---- Writing ---------------------------------------------------------------
   New names are 8.3 names (up to 8 characters, a dot, up to 3), as DOS
   made them: no long-name entries are written. A name in lower case keeps
   its case through the flags Windows NT added (byte 12). */

static void write32(uint8_t *p, uint32_t v) {
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

/* Set a FAT entry, in every copy of the FAT. */
static bool fat_set(uint32_t cluster, uint32_t value) {
    uint8_t sector[SECTOR_SIZE];
    uint32_t offset = cluster * 4;
    for (uint32_t copy = 0; copy < fat_count; copy++) {
        uint32_t lba = fat_start + copy * fat_size + offset / SECTOR_SIZE;
        if (!ata_read(drive, lba, 1, sector)) return false;
        uint8_t *p = sector + offset % SECTOR_SIZE;
        write32(p, (read32(p) & 0xF0000000) | (value & 0x0FFFFFFF));   /* keep the top 4 bits */
        if (!ata_write(drive, lba, 1, sector)) return false;
    }
    return true;
}

/* FSInfo counts the free clusters, to save a scan. We don't keep it up to
   date: before the first change, mark the count as unknown (0xFFFFFFFF),
   which every FAT driver must accept and recount. */
static void clear_fsinfo(void) {
    if (fsinfo_cleared || fsinfo_sector == 0 || fsinfo_sector == 0xFFFF) return;
    uint8_t sector[SECTOR_SIZE];
    if (!ata_read(drive, fsinfo_sector, 1, sector) || read32(sector) != 0x41615252) return;
    write32(sector + 488, 0xFFFFFFFF);            /* free clusters: unknown */
    write32(sector + 492, 0xFFFFFFFF);            /* next free: no hint     */
    if (ata_write(drive, fsinfo_sector, 1, sector)) fsinfo_cleared = true;
}

/* Take a free cluster, mark it as the last of its chain, and link it after
   `previous` (0: it starts a new chain). Its contents are zeroed if `zero`.
   Returns it, or 0 if the disk is full. */
static uint32_t alloc_cluster(uint32_t previous, bool zero) {
    clear_fsinfo();
    for (uint32_t n = 0; n < cluster_count; n++) {
        uint32_t c = 2 + (free_hint - 2 + n) % cluster_count;
        if (next_cluster(c) != FREE_CLUSTER) continue;
        if (!fat_set(c, END_MARK)) return 0;
        if (previous && !fat_set(previous, c)) return 0;
        free_hint = c + 1 < cluster_count + 2 ? c + 1 : 2;
        if (zero) {
            uint8_t *buffer = kmalloc(cluster_bytes);
            if (buffer == NULL) return 0;
            memset(buffer, 0, cluster_bytes);
            bool ok = ata_write(drive, cluster_to_sector(c), sectors_per_cluster, buffer);
            kfree(buffer);
            if (!ok) return 0;
        }
        return c;
    }
    return 0;
}

/* Give a whole chain back. */
static void free_chain(uint32_t cluster) {
    clear_fsinfo();
    while (cluster >= 2 && cluster < END_OF_CHAIN) {
        uint32_t next = next_cluster(cluster);
        fat_set(cluster, FREE_CLUSTER);
        if (cluster < free_hint) free_hint = cluster;
        cluster = next;
    }
}

/* Read or write the directory entry at `position` (sector * 16 + index). */
static bool entry_read(uint32_t position, struct dir_entry *e) {
    uint8_t sector[SECTOR_SIZE];
    if (!ata_read(drive, position / 16, 1, sector)) return false;
    memcpy(e, sector + (position % 16) * 32, 32);
    return true;
}

static bool entry_write(uint32_t position, const struct dir_entry *e) {
    uint8_t sector[SECTOR_SIZE];
    if (!ata_read(drive, position / 16, 1, sector)) return false;
    memcpy(sector + (position % 16) * 32, e, 32);
    return ata_write(drive, position / 16, 1, sector);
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

/* Turn a name into an 8.3 entry name. False if it does not fit. */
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
        else if (!((c >= '0' && c <= '9') || strchr_simple("!#$%&'()-@^_`{}~", c))) return false;
        if (part == 0) e->name[i] = c;
        else e->ext[i - dot - 1] = c;
    }
    /* All lower case: say so, and it shows as typed. Mixed: upper case. */
    if (lower[0] && !upper[0]) e->lowercase |= 0x08;
    if (lower[1] && !upper[1]) e->lowercase |= 0x10;
    return true;
}

/* Put entry `e` in the directory starting at `cluster`: in a free or
   deleted slot, or in a new cluster on the end. Returns its position, or 0. */
static uint32_t add_entry(uint32_t cluster, const struct dir_entry *e) {
    uint8_t sector[SECTOR_SIZE];
    uint32_t last = cluster;
    while (cluster >= 2 && cluster < END_OF_CHAIN) {
        for (uint32_t s = 0; s < sectors_per_cluster; s++) {
            uint32_t lba = cluster_to_sector(cluster) + s;
            if (!ata_read(drive, lba, 1, sector)) return 0;
            for (uint32_t i = 0; i < 16; i++) {
                uint8_t first = sector[i * 32];
                if (first == 0x00 || first == DELETED) {
                    memcpy(sector + i * 32, e, 32);
                    return ata_write(drive, lba, 1, sector) ? lba * 16 + i : 0;
                }
            }
        }
        last = cluster;
        cluster = next_cluster(cluster);
    }
    /* Full: grow the directory by a zeroed cluster. */
    uint32_t fresh = alloc_cluster(last, true);
    if (fresh == 0) return 0;
    uint32_t position = cluster_to_sector(fresh) * 16;
    return entry_write(position, e) ? position : 0;
}

/* Mark the entry at `position` deleted, and the long-name pieces before it. */
static bool delete_entry(uint32_t position) {
    struct dir_entry e;
    if (!entry_read(position, &e)) return false;
    e.name[0] = (char)DELETED;
    if (!entry_write(position, &e)) return false;
    /* The pieces sit just before it, in the same cluster. */
    uint32_t cluster_first = cluster_to_sector(
        2 + (position / 16 - data_start) / sectors_per_cluster) * 16;
    while (position > cluster_first) {
        position--;
        if (!entry_read(position, &e) || e.attributes != ATTR_LONG_NAME ||
            (uint8_t)e.name[0] == DELETED) {
            break;
        }
        e.name[0] = (char)DELETED;
        entry_write(position, &e);
    }
    return true;
}

static void node_from_entry(const struct dir_entry *e, uint32_t position, struct vfs_node *out) {
    bool directory = e->attributes & ATTR_DIRECTORY;
    *out = (struct vfs_node){
        .is_directory = directory,
        .mode  = directory ? 0x4000 | 0755 : 0x8000 | 0644,
        .links = 1,
        .mtime = fat_time(e->modified),
        .id    = entry_cluster(e) | ((uint64_t)position << 32),
        .size  = e->size,
        .ops   = &fat_ops,
    };
    format_name(e, out->name);
}

static bool fat_create(const struct vfs_node *dir, const char *name, size_t length,
                       bool directory, struct vfs_node *out) {
    struct dir_entry e;
    memset(&e, 0, sizeof(e));
    if (!make_short_name(name, length, &e)) return false;
    e.attributes = directory ? ATTR_DIRECTORY : ATTR_ARCHIVE;
    fat_now(e.modified);
    memcpy(e.created + 3, e.modified, 4);         /* created: time, then date */
    if (directory) {
        /* A directory starts with "." (itself) and ".." (its parent; 0 for the root). */
        uint32_t c = alloc_cluster(0, true);
        if (c == 0) return false;
        set_cluster(&e, c);
        struct dir_entry dot = e, dotdot = e;
        memcpy(dot.name, ".       ", 8);
        memcpy(dot.ext, "   ", 3);
        dot.lowercase = 0;
        dotdot = dot;
        dotdot.name[1] = '.';
        uint32_t parent = dir_cluster(dir);
        set_cluster(&dotdot, parent == root_cluster ? 0 : parent);
        uint32_t base = cluster_to_sector(c) * 16;
        if (!entry_write(base, &dot) || !entry_write(base + 1, &dotdot)) {
            free_chain(c);
            return false;
        }
    }
    uint32_t position = add_entry(dir_cluster(dir), &e);
    if (position == 0) {
        if (directory) free_chain(entry_cluster(&e));
        return false;
    }
    node_from_entry(&e, position, out);
    return true;
}

static int64_t fat_write(struct vfs_node *file, uint64_t offset, const void *buffer,
                         uint64_t length) {
    struct dir_entry e;
    uint32_t position = NODE_ENTRY(file);
    if (position == 0 || !entry_read(position, &e)) return -1;
    if (offset + length > 0xFFFFFFFFull) return -1;       /* FAT files stop at 4 GiB */
    if (length == 0) return 0;
    uint8_t *data = kmalloc(cluster_bytes);
    if (data == NULL) return -1;

    /* Find (or make) the cluster `offset` falls in. A file with no data
       yet has no cluster at all. */
    uint32_t first = entry_cluster(&e);
    bool fresh = false;
    if (first < 2) {
        /* Zeroed if the write starts past it: then nobody overwrites it. */
        first = alloc_cluster(0, offset >= cluster_bytes);
        fresh = offset < cluster_bytes;
        if (first == 0) goto fail;
        set_cluster(&e, first);
    }
    uint32_t cluster = first;
    for (uint64_t skip = offset / cluster_bytes; skip > 0; skip--) {
        uint32_t next = next_cluster(cluster);
        if (next >= END_OF_CHAIN) {
            next = alloc_cluster(cluster, true);  /* a gap: zeroes, as the reader will see */
            if (next == 0) goto fail;
        }
        fresh = false;
        cluster = next;
    }

    const uint8_t *in = buffer;
    uint64_t done = 0;
    while (done < length) {
        uint64_t start = (offset + done) % cluster_bytes;
        uint64_t chunk = cluster_bytes - start;
        if (chunk > length - done) chunk = length - done;
        uint32_t lba = cluster_to_sector(cluster);
        if (chunk == cluster_bytes) {
            /* A whole cluster: straight from the caller's buffer. */
            if (!ata_write(drive, lba, sectors_per_cluster, in + done)) goto fail;
        } else {
            /* Part of one: read the rest of it first (or zeroes, if new). */
            if (fresh) memset(data, 0, cluster_bytes);
            else if (!ata_read(drive, lba, sectors_per_cluster, data)) goto fail;
            memcpy(data + start, in + done, chunk);
            if (!ata_write(drive, lba, sectors_per_cluster, data)) goto fail;
        }
        done += chunk;
        if (done < length) {
            uint32_t next = next_cluster(cluster);
            fresh = next >= END_OF_CHAIN;
            if (fresh && (next = alloc_cluster(cluster, false)) == 0) goto fail;
            cluster = next;
        }
    }
    kfree(data);
    if (offset + length > e.size) e.size = offset + length;
    fat_now(e.modified);
    e.attributes |= ATTR_ARCHIVE;
    if (!entry_write(position, &e)) return -1;
    file->size = e.size;
    file->id = first | ((uint64_t)position << 32);
    file->mtime = fat_time(e.modified);
    return (int64_t)length;

fail:
    kfree(data);
    /* Keep what was allocated (it is in the chain) and record it, so no
       cluster is lost; the size says how much is valid. */
    entry_write(position, &e);
    return -1;
}

static bool fat_truncate(struct vfs_node *file) {
    struct dir_entry e;
    uint32_t position = NODE_ENTRY(file);
    if (position == 0 || !entry_read(position, &e)) return false;
    free_chain(entry_cluster(&e));
    set_cluster(&e, 0);
    e.size = 0;
    fat_now(e.modified);
    if (!entry_write(position, &e)) return false;
    file->size = 0;
    file->id = (uint64_t)position << 32;
    return true;
}

static bool has_entries(const struct vfs_node *entry, void *context) {
    (void)entry;
    *(bool *)context = true;
    return false;
}

static bool fat_remove(const struct vfs_node *dir, const char *name, size_t length) {
    struct vfs_node node;
    if (!fat_lookup(dir, name, length, &node) || NODE_ENTRY(&node) == 0) return false;
    if (node.is_directory) {
        bool full = false;
        for_each_entry(dir_cluster(&node), has_entries, &full);
        if (full) return false;                 /* only empty directories */
    }
    if (!delete_entry(NODE_ENTRY(&node))) return false;
    free_chain(NODE_CLUSTER(&node));
    return true;
}

static bool fat_rename(const struct vfs_node *from, const char *name, size_t length,
                       const struct vfs_node *to, const char *new_name, size_t new_length) {
    struct vfs_node node;
    struct dir_entry e, renamed;
    if (!fat_lookup(from, name, length, &node) || NODE_ENTRY(&node) == 0 ||
        !entry_read(NODE_ENTRY(&node), &e)) {
        return false;
    }
    renamed = e;
    if (!make_short_name(new_name, new_length, &renamed)) return false;
    /* The new entry first: if the disk fails in between, the file has two
       names rather than none. */
    if (add_entry(dir_cluster(to), &renamed) == 0) return false;
    if (!delete_entry(NODE_ENTRY(&node))) return false;
    /* A directory that moved: its ".." must point to its new parent. */
    if (node.is_directory && dir_cluster(from) != dir_cluster(to)) {
        struct dir_entry dotdot;
        uint32_t position = cluster_to_sector(NODE_CLUSTER(&node)) * 16 + 1;
        if (entry_read(position, &dotdot) && dotdot.name[0] == '.' && dotdot.name[1] == '.') {
            set_cluster(&dotdot, dir_cluster(to) == root_cluster ? 0 : dir_cluster(to));
            entry_write(position, &dotdot);
        }
    }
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
};
