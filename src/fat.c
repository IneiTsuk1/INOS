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

#define END_OF_CHAIN   0x0FFFFFF8   /* FAT values from here up mean "last cluster" */
#define ATTR_DIRECTORY 0x10
#define ATTR_VOLUME_ID 0x08
#define ATTR_LONG_NAME 0x0F         /* a piece of a long file name: skip it */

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
    uint32_t fat_count  = boot[16];
    uint32_t fat_size   = read32(boot + 36);
    root_cluster        = read32(boot + 44);

    fat_start     = reserved;
    data_start    = reserved + fat_count * fat_size;
    cluster_bytes = sectors_per_cluster * SECTOR_SIZE;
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

/* Look up the cluster that follows `cluster` in the file allocation table. */
static uint32_t next_cluster(uint32_t cluster) {
    static uint8_t sector[SECTOR_SIZE];
    static uint32_t cached = 0xFFFFFFFF;          /* which FAT sector is in `sector` */
    uint32_t offset = cluster * 4;                /* 4 bytes per FAT32 entry */
    uint32_t lba = fat_start + offset / SECTOR_SIZE;
    if (lba != cached) {
        if (!ata_read(drive, lba, 1, sector)) return END_OF_CHAIN;
        cached = lba;
    }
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
                .id           = ((uint32_t)e->cluster_high << 16) | e->cluster_low,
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
    return dir->id ? dir->id : root_cluster;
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
                              .links = 1, .id = root_cluster, .ops = &fat_ops };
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
    uint32_t cluster = file->id;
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

const struct vfs_ops fat_ops = {
    .type   = "fat32",
    .root   = fat_root,
    .lookup = fat_lookup,
    .list   = fat_list,
    .read   = fat_read,
};
