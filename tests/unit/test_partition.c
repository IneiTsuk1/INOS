/* Partition tables, right and damaged, on a disk in memory. */
#include "unit.h"
#include "kernel_stubs.h"
#include "blockdev.h"
#include "string.h"

void partition_scan(struct blockdev *disk);

#define SECTORS 4096
static uint8_t data[64][SECTOR_SIZE];           /* the disk's first sectors */
static struct blockdev found[16];
static int count;
static uint32_t sector_size = SECTOR_SIZE;      /* the disk's own; it is read in pieces of 512 bytes */

bool blockdev_read(struct blockdev *d, uint64_t lba, uint32_t n, void *buffer) {
    (void)d;
    if (lba + n > 64) return false;
    memcpy(buffer, data[lba], n * SECTOR_SIZE);
    return true;
}

bool blockdev_add(struct blockdev *d) {
    if (count < 16) found[count++] = *d;
    return false;                               /* so that the caller can use the struct again */
}

static int scan(const char *name) {
    struct blockdev disk = { .sectors = SECTORS, .max_sectors = 128, .sector_size = sector_size };
    memcpy(disk.name, name, strlen(name) + 1);
    count = 0;
    partition_scan(&disk);
    return count;
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static void mbr_entry(int i, uint8_t type, uint32_t first, uint32_t sectors) {
    uint8_t *e = (uint8_t *)data + 446 + 16 * i;
    e[4] = type;
    put32(e + 8, first);
    put32(e + 12, sectors);
    data[0][510] = 0x55;
    data[0][511] = 0xAA;
}

TEST(mbr) {
    memset(data, 0, sizeof(data));
    CHECK_INT(scan("vda"), 0);                  /* no table */
    mbr_entry(0, 0x83, 2048, 1000);
    mbr_entry(2, 0x0C, 3048, 1048);             /* to the last sector */
    CHECK_INT(scan("vda"), 2);
    CHECK_TEXT(found[0].name, "vda1");
    CHECK_INT(found[0].start, 2048);
    CHECK_INT(found[0].sectors, 1000);
    CHECK_INT(found[1].start, 3048);
    scan("nvme0");
    CHECK_TEXT(found[0].name, "nvme0p1");       /* a digit before the number: a p */
}

TEST(mbr_damaged) {
    memset(data, 0, sizeof(data));
    mbr_entry(0, 0x83, 2048, SECTORS);          /* runs past the end */
    mbr_entry(1, 0x83, 0xFFFFFFFF, 0xFFFFFFFF);
    mbr_entry(2, 0x83, 0, 10);                  /* over the table itself */
    CHECK_INT(scan("vda"), 0);
    memset(data, 0, sizeof(data));
    mbr_entry(0, 0x83, 2048, 100);
    data[0][446 + 16] = 0x12;                   /* no such boot flag: not a table */
    CHECK_INT(scan("vda"), 0);
    data[0][446 + 16] = 0;
    memcpy(data[0] + 82, "FAT32", 5);           /* a FAT disk's own boot sector */
    CHECK_INT(scan("vda"), 0);
    memset(data[0] + 82, 0, 5);
    CHECK_INT(scan("vda"), 1);
    memcpy(data[0] + 3, "NTFS    ", 8);         /* and those of NTFS and exFAT */
    CHECK_INT(scan("vda"), 0);
    memcpy(data[0] + 3, "EXFAT   ", 8);
    CHECK_INT(scan("vda"), 0);
}

static void gpt_header(uint64_t entries, uint32_t number, uint32_t size) {
    memset(data, 0, sizeof(data));
    mbr_entry(0, 0xEE, 1, SECTORS - 1);
    memcpy(data[1], "EFI PART", 8);
    put64(data[1] + 72, entries);
    put32(data[1] + 80, number);
    put32(data[1] + 84, size);
}

static void gpt_entry(uint32_t size, int i, uint64_t first, uint64_t last) {
    uint8_t *e = (uint8_t *)data + 2 * SECTOR_SIZE + size * (uint32_t)i;
    e[0] = 1;                                   /* some type */
    put64(e + 32, first);
    put64(e + 40, last);
}

TEST(gpt) {
    gpt_header(2, 128, 128);
    gpt_entry(128, 0, 2048, 3047);
    gpt_entry(128, 5, 3048, 4000);              /* in the second sector of entries */
    CHECK_INT(scan("sda"), 2);
    CHECK_INT(found[0].sectors, 1000);
    CHECK_INT(found[1].start, 3048);
    gpt_header(2, 128, 256);                    /* bigger entries */
    gpt_entry(256, 1, 2048, 2048);
    CHECK_INT(scan("sda"), 1);
    CHECK_INT(found[0].sectors, 1);
}

TEST(gpt_damaged) {
    gpt_header(2, 128, 0);                      /* a size of 0 must not divide */
    CHECK_INT(scan("sda"), 0);
    gpt_header(2, 128, 192);                    /* entries across sectors */
    CHECK_INT(scan("sda"), 0);
    gpt_header(SECTORS, 128, 128);              /* the entries are outside */
    CHECK_INT(scan("sda"), 0);
    gpt_header(2, 0xFFFFFFFF, 128);
    gpt_entry(128, 0, 3000, 2999);              /* ends before it starts */
    gpt_entry(128, 1, 0, 0xFFFFFFFFFFFFFFFFull);
    gpt_entry(128, 2, 2048, 4096);              /* one sector too long */
    CHECK_INT(scan("sda"), 0);
    memset(data[1], 0, SECTOR_SIZE);            /* no header at all */
    CHECK_INT(scan("sda"), 0);
}

/* A disk with sectors of 4 KiB: its tables count in those, and we in 512 bytes. */
TEST(big_sectors) {
    sector_size = 4096;
    memset(data, 0, sizeof(data));
    mbr_entry(0, 0x83, 256, 100);
    CHECK_INT(scan("vda"), 1);
    CHECK_INT(found[0].start, 2048);
    CHECK_INT(found[0].sectors, 800);
    mbr_entry(0, 0x83, 256, SECTORS / 8);       /* would fit, were they small */
    CHECK_INT(scan("vda"), 0);

    memset(data, 0, sizeof(data));
    mbr_entry(0, 0xEE, 1, SECTORS / 8 - 1);
    memcpy(data[8], "EFI PART", 8);             /* sector 1 is at 4 KiB */
    put64(data[8] + 72, 2);
    put32(data[8] + 80, 128);
    put32(data[8] + 84, 128);
    data[16][0] = 1;
    put64(data[16] + 32, 256);
    put64(data[16] + 40, 511);                  /* the last sector of all */
    CHECK_INT(scan("nvme1"), 1);
    CHECK_TEXT(found[0].name, "nvme1p1");
    CHECK_INT(found[0].start, 2048);
    CHECK_INT(found[0].sectors, 2048);
    put64(data[16] + 40, 512);
    CHECK_INT(scan("nvme1"), 0);
    sector_size = SECTOR_SIZE;
}
