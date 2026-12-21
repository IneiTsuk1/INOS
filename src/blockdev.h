#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Block devices: every disk, whatever its controller (IDE, virtio, AHCI,
   NVMe), and every partition on one, as the same kind of thing. A driver
   fills in a struct blockdev and adds it; file systems, swap and the
   shell then read and write sectors through blockdev_read and
   blockdev_write, which go through the block cache (bcache.h).

   This layer also handles errors for every driver: a failed transfer is
   retried (after the driver's reset, if it has one), the bad sector is
   reported, and a disk that keeps failing becomes read-only instead of
   carrying on with half-written data. */

#define SECTOR_SIZE      512
#define BLOCKDEV_MAX     16
#define BLOCKDEV_RETRIES 3          /* tries per transfer before it fails     */
#define BLOCKDEV_MAX_ERRORS 8       /* failed transfers before read-only      */

struct blockdev;

/* What a driver provides. `count` is at most the device's max_sectors,
   and the range is always inside the disk. */
struct blockdev_ops {
    bool (*read)(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer);
    bool (*write)(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer);
    /* Make what was written durable (the disk's own cache). NULL: writes
       are durable when they are done. */
    bool (*flush)(struct blockdev *d);
    /* Get the controller back into a known state after an error. NULL if
       there is nothing to do. */
    void (*reset)(struct blockdev *d);
};

struct blockdev {
    char name[12];                  /* "ata0", "vda", "sda", "nvme0", "vda1" */
    char model[41];
    uint64_t sectors;
    uint32_t max_sectors;           /* per driver call */
    const struct blockdev_ops *ops; /* NULL for a partition */
    void *driver;                   /* the driver's own data */
    struct blockdev *parent;        /* a partition: sectors start.. of parent */
    uint64_t start;
    int index;                      /* set by blockdev_add */
    /* Counters, and what error handling decided. */
    uint64_t sectors_read, sectors_written;
    uint64_t retries, failures;
    uint64_t last_bad_sector;
    bool read_only;
    uint32_t fail_next;             /* test: make the next N driver calls fail */
};

/* Register a device (its memory stays the driver's). False if the table
   is full. Disks are also scanned for partitions (partition.c). */
bool blockdev_add(struct blockdev *d);

/* Look one up: by number (0..count-1) or by name. NULL if there is none. */
int blockdev_count(void);
struct blockdev *blockdev_get(int index);
struct blockdev *blockdev_find(const char *name);

/* Read or write `count` sectors from sector `lba` of the device, through
   the block cache. False on error (after retries), if the range is
   outside the device, or for a write to a read-only one. */
bool blockdev_read(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer);
bool blockdev_write(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer);

/* Make every write so far durable. */
bool blockdev_flush(struct blockdev *d);

/* Only the block cache calls this: a transfer on a whole disk, straight
   to the driver, split to max_sectors, with retries and error handling. */
bool blockdev_transfer(struct blockdev *disk, bool write, uint64_t lba, uint32_t count, void *buffer);

/* The whole disk a device is on, and where its sector 0 is there. */
struct blockdev *blockdev_disk(struct blockdev *d, uint64_t *offset);

/* The shell's disk command: every device, its size and its error counts. */
void blockdev_list(void);
