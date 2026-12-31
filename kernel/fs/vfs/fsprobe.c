#include "fsprobe.h"
#include "blockdev.h"
#include "heap.h"
#include "string.h"

/* ext2, ext3 and ext4: the superblock at byte 1024. */
#define EXT_MAGIC_AT        56
#define EXT_COMPAT_AT       92
#define EXT_INCOMPAT_AT     96
#define EXT_RO_COMPAT_AT    100
#define EXT_LABEL_AT        120
#define EXT_LABEL_BYTES     16
#define EXT_COMPAT_JOURNAL  0x0004
#define EXT2_INCOMPAT       0x0006          /* file types in directories, a journal to replay */
#define EXT2_RO_COMPAT      0x0003          /* sparse superblocks, large files */

/* exFAT: the label is an entry of the root directory. */
#define EXFAT_LABEL_ENTRY   0x83
#define EXFAT_LABEL_CHARS   11

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }

static void set_label(struct fs_identity *out, const uint8_t *text, size_t length, size_t step) {
    size_t n = 0;
    for (size_t i = 0; i < length && n < sizeof(out->label) - 1; i++) {
        uint32_t c = step == 2 ? get16(text + 2 * i) : text[i];
        if (c == 0) break;
        out->label[n++] = c >= ' ' && c <= '~' ? (char)c : '?';
    }
    while (n > 0 && out->label[n - 1] == ' ') n--;
    out->label[n] = '\0';
}

static bool label_is(const char *label, const char *wanted) {
    for (; *wanted; label++, wanted++) {
        char c = *label >= 'A' && *label <= 'Z' ? (char)(*label + 32) : *label;
        if (c != *wanted) return false;
    }
    return *label == '\0';
}

static void set_type(struct fs_identity *out, const char *type) {
    memcpy(out->type, type, strlen(type) + 1);
}

/* The label of an exFAT disk, from the first sector of its root directory:
   mkfs and Windows put it among the first entries. */
static void exfat_label(struct blockdev *d, const uint8_t *boot, struct fs_identity *out) {
    uint32_t heap = get32(boot + 88), root = get32(boot + 96);
    uint8_t sector_shift = boot[108], cluster_shift = boot[109];
    if (sector_shift < 9 || sector_shift > 12 || cluster_shift > 25 - sector_shift || root < 2) return;
    uint64_t lba = ((uint64_t)heap + ((uint64_t)(root - 2) << cluster_shift)) << (sector_shift - 9);
    uint8_t *sector = kmalloc(SECTOR_SIZE);
    if (sector && blockdev_read(d, lba, 1, sector)) {
        for (const uint8_t *e = sector; e < sector + SECTOR_SIZE && e[0] != 0; e += 32) {
            if (e[0] != EXFAT_LABEL_ENTRY) continue;
            set_label(out, e + 2, e[1] < EXFAT_LABEL_CHARS ? e[1] : EXFAT_LABEL_CHARS, 2);
            break;
        }
    }
    kfree(sector);
}

/* The FAT32 label: an entry of the root directory, which is what other
   systems change, or else the copy in the boot sector. */
static void fat_label(struct blockdev *d, const uint8_t *boot, struct fs_identity *out) {
    uint32_t scale = get16(boot + 11) / SECTOR_SIZE, root = get32(boot + 44);
    set_label(out, boot + 71, 11, 1);
    if (scale == 0 || scale > 8 || root < 2) return;
    uint64_t lba = (get16(boot + 14) + (uint64_t)boot[16] * get32(boot + 36) + (uint64_t)(root - 2) * boot[13]) * scale;
    uint8_t *sector = kmalloc(SECTOR_SIZE);
    if (sector && blockdev_read(d, lba, 1, sector)) {
        for (const uint8_t *e = sector; e < sector + SECTOR_SIZE && e[0] != 0; e += 32) {
            /* 0x08: a label. With more bits it is a piece of a long name. */
            if (e[0] == 0xE5 || (e[11] & 0x3F) == 0x0F || !(e[11] & 0x08)) continue;
            set_label(out, e, 11, 1);
            break;
        }
    }
    kfree(sector);
}

static bool look(struct blockdev *d, uint8_t *data, struct fs_identity *out) {
    if (!blockdev_read(d, 0, 1, data)) return false;
    if (memcmp(data, "LUKS\xBA\xBE", 6) == 0) {
        set_type(out, "luks");
        return true;                        /* whose it is, shows when it is open */
    }
    if (data[510] == 0x55 && data[511] == 0xAA) {
        if (memcmp(data + 3, "NTFS    ", 8) == 0) {
            set_type(out, "ntfs");
            return true;
        }
        if (memcmp(data + 3, "EXFAT   ", 8) == 0) {
            set_type(out, "exfat");
            exfat_label(d, data, out);
            return true;
        }
        if (memcmp(data + 82, "FAT32   ", 8) == 0) {
            set_type(out, "fat32");
            fat_label(d, data, out);
            return true;
        }
    }
    if (!blockdev_read(d, 2, 1, data) || get16(data + EXT_MAGIC_AT) != 0xEF53) return false;
    if ((get32(data + EXT_INCOMPAT_AT) & ~EXT2_INCOMPAT) || (get32(data + EXT_RO_COMPAT_AT) & ~EXT2_RO_COMPAT)) {
        set_type(out, "ext4");
    } else {
        set_type(out, get32(data + EXT_COMPAT_AT) & EXT_COMPAT_JOURNAL ? "ext3" : "ext2");
    }
    set_label(out, data + EXT_LABEL_AT, EXT_LABEL_BYTES, 1);
    return true;
}

bool fs_identify(struct blockdev *d, struct fs_identity *out) {
    memset(out, 0, sizeof(*out));
    uint8_t *data = kmalloc(SECTOR_SIZE);
    bool known = data && look(d, data, out);
    kfree(data);
    if (label_is(out->label, "inos-data")) out->mark = MARK_DATA;
    /* Only these can be started from. */
    if (label_is(out->label, "inos-root") && (strcmp(out->type, "ext2") == 0 || strcmp(out->type, "ext3") == 0)) {
        out->mark = MARK_ROOT;
    }
    return known;
}
