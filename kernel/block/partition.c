#include "partition.h"
#include "blockdev.h"
#include "heap.h"
#include "print.h"
#include "string.h"

/* Partition tables (item 45): find the partitions on a disk and add each
   one as a block device of its own, "ata0p1" or "vda1", whose sector 0 is
   the partition's first sector. File systems then mount a partition just
   as they mount a whole disk.

   Two kinds of table:
   - MBR (the PC's original one): sector 0 ends with 55 AA and holds four
     16-byte entries at byte 446. Type 0xEE means "this disk uses GPT".
     Extended partitions (types 0x05, 0x0F) are not followed.
   - GPT: sector 1 holds a header ("EFI PART") that says where its table
     of 128-byte entries is.
   Both count in the disk's own sectors, which can be bigger than 512 bytes
   (item 88); block devices always count in 512-byte ones. */

#define MBR_ENTRIES   446
#define MBR_TYPE_GPT  0xEE
#define GPT_SIGNATURE "EFI PART"
#define MAX_PARTITIONS 8                /* per disk */

struct __attribute__((packed)) mbr_entry {
    uint8_t boot;                       /* 0x80 bootable, else 0 */
    uint8_t chs_first[3];
    uint8_t type;                       /* 0: unused */
    uint8_t chs_last[3];
    uint32_t first;                     /* LBA */
    uint32_t count;
};
_Static_assert(sizeof(struct mbr_entry) == 16, "MBR entries are 16 bytes");

struct __attribute__((packed)) gpt_header {
    char signature[8];
    uint32_t revision, header_size, header_crc, reserved;
    uint64_t current_lba, backup_lba, first_usable, last_usable;
    uint8_t disk_guid[16];
    uint64_t entries_lba;
    uint32_t entry_count, entry_size, entries_crc;
};

struct __attribute__((packed)) gpt_entry {
    uint8_t type_guid[16];              /* all zero: unused */
    uint8_t partition_guid[16];
    uint64_t first, last;               /* LBA, inclusive */
    uint64_t attributes;
    uint16_t name[36];                  /* UTF-16 */
};

/* "ata0" + 1 -> "ata0p1"; "vda" + 1 -> "vda1", as Linux names them. */
static void partition_name(const char *disk, int number, char *out, size_t size) {
    size_t n = strlen(disk);
    if (n + 3 >= size) n = size - 4;
    memcpy(out, disk, n);
    if (n > 0 && disk[n - 1] >= '0' && disk[n - 1] <= '9') out[n++] = 'p';
    out[n++] = (char)('0' + number);
    out[n] = '\0';
}

/* A struct for a new partition. Those of a disk that was pulled out are used
   again, not freed: somebody may have looked one up just before. */
static struct blockdev *new_partition(void) {
    static struct blockdev *all[BLOCKDEV_MAX];
    static struct mutex lock;
    struct blockdev *p = NULL;
    mutex_lock(&lock);
    for (int i = 0; i < BLOCKDEV_MAX && p == NULL; i++) {
        if (all[i] == NULL) {
            p = all[i] = kmalloc(sizeof(*p));
            if (p == NULL) break;
            memset(p, 0, sizeof(*p));
        } else if (__atomic_load_n(&all[i]->index, __ATOMIC_ACQUIRE) < 0) {
            p = all[i];
        }
    }
    if (p) p->index = 0;                /* taken */
    mutex_unlock(&lock);
    return p;
}

static void add_partition(struct blockdev *disk, int number, uint64_t first, uint64_t count,
                          const char *kind) {
    if (number > 9 || count == 0 || first == 0 || first >= disk->sectors ||
        count > disk->sectors - first) {
        kprintf("partition: %s entry %d is outside the disk: ignored\n", disk->name, number);
        return;
    }
    struct blockdev *p = new_partition();
    if (p == NULL) return;
    partition_name(disk->name, number, p->name, sizeof(p->name));
    size_t k = strlen(kind);
    if (k >= sizeof(p->model)) k = sizeof(p->model) - 1;
    memcpy(p->model, kind, k);
    p->model[k] = '\0';
    p->sectors = count;
    p->max_sectors = disk->max_sectors;
    p->parent = disk;
    p->start = first;
    kprintf("partition: %s: %s, sectors %lu-%lu (%lu MiB)\n", p->name, kind, first,
            first + count - 1, count / 2048);
    if (!blockdev_add(p)) p->index = -1;
}

static bool all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) if (p[i]) return false;
    return true;
}

static void scan_gpt(struct blockdev *disk, uint32_t per) {
    uint8_t *sector = kmalloc(SECTOR_SIZE);
    if (sector == NULL) return;
    if (!blockdev_read(disk, per, 1, sector) || memcmp(sector, GPT_SIGNATURE, 8) != 0) {
        kprintf("partition: %s: the MBR says GPT, but there is no GPT header\n", disk->name);
        kfree(sector);
        return;
    }
    struct gpt_header h;
    memcpy(&h, sector, sizeof(h));
    if (h.entry_size < sizeof(struct gpt_entry) || h.entry_size > SECTOR_SIZE ||
        (SECTOR_SIZE % h.entry_size) != 0 || h.entries_lba >= disk->sectors / per) {
        kprintf("partition: %s: the GPT header is damaged\n", disk->name);
        kfree(sector);
        return;
    }
    uint32_t per_sector = SECTOR_SIZE / h.entry_size;
    uint32_t count = h.entry_count < 128 ? h.entry_count : 128;
    int number = 0;
    for (uint32_t i = 0; i < count && number < MAX_PARTITIONS; i++) {
        if (i % per_sector == 0 && !blockdev_read(disk, h.entries_lba * per + i / per_sector, 1, sector)) break;
        struct gpt_entry e;
        memcpy(&e, sector + (i % per_sector) * h.entry_size, sizeof(e));
        if (all_zero(e.type_guid, 16)) continue;
        if (e.last < e.first || e.last >= disk->sectors / per) continue;
        add_partition(disk, ++number, e.first * per, (e.last - e.first + 1) * per, "GPT partition");
    }
    kfree(sector);
}

void partition_scan(struct blockdev *disk) {
    uint32_t per = disk->sector_size / SECTOR_SIZE;     /* 1, but for bigger sectors */
    uint8_t *sector = kmalloc(SECTOR_SIZE);
    if (sector == NULL) return;
    if (!blockdev_read(disk, 0, 1, sector) || sector[510] != 0x55 || sector[511] != 0xAA) {
        kfree(sector);
        return;                         /* no table: the whole disk is one file system */
    }
    /* A FAT boot sector also ends with 55 AA. Its "file system type"
       text marks it: then sector 0 is not a partition table. Those of NTFS and
       exFAT have theirs at byte 3. */
    if (memcmp(sector + 82, "FAT32", 5) == 0 || memcmp(sector + 54, "FAT", 3) == 0 ||
        memcmp(sector + 3, "NTFS    ", 8) == 0 || memcmp(sector + 3, "EXFAT   ", 8) == 0) {
        kfree(sector);
        return;
    }
    struct mbr_entry entries[4];
    memcpy(entries, sector + MBR_ENTRIES, sizeof(entries));
    kfree(sector);
    for (int i = 0; i < 4; i++) {
        if (entries[i].boot != 0 && entries[i].boot != 0x80) return;   /* not an MBR */
    }
    for (int i = 0; i < 4; i++) {
        if (entries[i].type == MBR_TYPE_GPT) {
            scan_gpt(disk, per);
            return;
        }
    }
    for (int i = 0; i < 4; i++) {
        const struct mbr_entry *e = &entries[i];
        if (e->type == 0) continue;
        if (e->type == 0x05 || e->type == 0x0F || e->type == 0x85) {
            kprintf("partition: %s: extended partition %d is not followed\n", disk->name, i + 1);
            continue;
        }
        static const char hex[] = "0123456789abcdef";
        char kind[32] = "MBR partition, type 0x";
        size_t n = strlen(kind);
        kind[n] = hex[e->type >> 4];
        kind[n + 1] = hex[e->type & 15];
        kind[n + 2] = '\0';
        add_partition(disk, i + 1, (uint64_t)e->first * per, (uint64_t)e->count * per, kind);
    }
}
