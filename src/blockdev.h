#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lock.h"
#include "mutex.h"
#include "thread.h"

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
#define BLOCKDEV_MAX     32
#define BLOCKDEV_RETRIES 3          /* tries per transfer before it fails     */
#define BLOCKDEV_MAX_ERRORS 8       /* failed transfers before read-only      */

struct blockdev;
struct device_guard;
struct thread;

/* One command to a disk (item 82). A disk has a fixed set of them, as many
   as it can work on at once. Whoever wants one takes it
   (blockdev_request_get), fills in op, lba, count and the memory pieces,
   and sends it (blockdev_submit). When the disk is done, from its
   interrupt, either `finished` is called, or blockdev_wait returns. */
enum blk_op { BLK_READ, BLK_WRITE, BLK_FLUSH };

/* Memory a request reads into or writes from: physically contiguous, so
   within one page. Starts on a multiple of 4 bytes; every piece but the
   first starts, and every piece but the last ends, on a page boundary. */
struct blk_piece {
    uint64_t phys;
    uint32_t bytes;
};
#define BLK_MAX_PIECES  33          /* 128 KiB that starts inside a page */
#define BLK_MAX_SECTORS 256

struct blk_request {
    struct blockdev *disk;
    enum blk_op op;
    uint64_t lba;                   /* in 512-byte sectors, as everywhere */
    uint32_t count;
    int pieces;
    struct blk_piece piece[BLK_MAX_PIECES];
    /* Called with the result in `ok`, with interrupts off: it may not sleep,
       and gives the request back itself. NULL: someone calls blockdev_wait. */
    void (*finished)(struct blk_request *r);
    void *item[BLK_MAX_PIECES - 1]; /* for whoever sent it: one per page */
    int items;
    bool ok;
    bool done;
    bool reachable;                 /* the device may reach the pieces now */
    struct thread *waiter;
    int slot;                       /* its number: 0 to depth - 1 */
    struct blk_request *next;       /* free, or on a driver's list */
};

/* What a driver provides: `submit` if it can queue commands, else `read`
   and `write`, which return when the transfer is done. `count` is at most
   the device's max_sectors, and the range is always inside the disk and
   lined up on its sector size. */
struct blockdev_ops {
    bool (*read)(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer);
    bool (*write)(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer);
    /* Make what was written durable (the disk's own cache). NULL: writes
       are durable when they are done. (With `submit`: a BLK_FLUSH.) */
    bool (*flush)(struct blockdev *d);
    /* Get the controller back into a known state after an error. NULL if
       there is nothing to do. */
    void (*reset)(struct blockdev *d);

    /* Send a request to the disk. It must not sleep. When the disk
       answers, the driver calls blockdev_complete. */
    void (*submit)(struct blockdev *d, struct blk_request *r);
    /* Complete whatever the disk has finished: what the interrupt does,
       for when there is none, or one got lost. */
    void (*poll)(struct blockdev *d);
    /* The disk has not answered for BLOCKDEV_TIMEOUT_MS: stop it, so that it
       no longer touches memory, and complete everything it had as failed. */
    void (*give_up)(struct blockdev *d);
};

#define BLOCKDEV_TIMEOUT_MS 10000

struct blockdev {
    char name[12];                  /* "ata0", "vda", "sda", "nvme0", "vda1" */
    char model[41];
    uint64_t sectors;               /* of 512 bytes, whatever sector_size is */
    uint32_t max_sectors;           /* per driver call */
    uint32_t sector_size;           /* the smallest piece the disk itself reads or
                                       writes: 512 (also if 0), or up to 4096 (item 88) */
    const struct blockdev_ops *ops; /* NULL for a partition */
    void *driver;                   /* the driver's own data */
    struct device_guard *guard;     /* the device that reads and writes the pieces of requests
                                       itself, which it may from submit to complete (dma.h).
                                       NULL: the driver copies them, or sees to it */
    struct blockdev *parent;        /* a partition: sectors start.. of parent */
    uint64_t start;
    int index;                      /* set by blockdev_add; -1: removed */
    bool removable;                 /* it can be pulled out (a USB stick) */
    volatile bool gone;             /* a whole disk that was: every transfer fails at once */
    int users;                      /* calls that work on it now (blockdev_remove waits for them) */
    /* Requests (whole disks only). The driver sets depth: how many at once. */
    int depth;
    bool flush_alone;               /* a flush may not be queued with other commands (NCQ) */
    bool no_interrupt;              /* completions must be polled for */
    struct blk_request *requests, *free_requests;
    struct lock queue_lock;         /* guards the free list and what follows */
    struct wait_queue queue_waiters;
    int active;                     /* sent, not completed */
    bool alone;                     /* a flush has the disk to itself, or waits to */
    int most_active;                /* the most there were at once */
    uint64_t completed;
    struct mutex rmw_lock;          /* one writer of part of a disk sector at a time */
    /* Counters, and what error handling decided. */
    uint64_t sectors_read, sectors_written;
    uint64_t moved_in, moved_out;   /* a whole disk: sectors that it really read and wrote, whoever
                                       asked. What the block cache had is not in them */
    uint64_t retries, failures;
    uint64_t last_bad_sector;
    bool read_only;
    /* What storage.c decided. Until it lets a disk or partition be written,
       every blockdev_write to it fails: other systems' disks stay as they are. */
    bool may_write;
    char holds[8];                  /* "ext4", "ntfs", "luks" (fsprobe.h); "": nothing we know */
    bool ours;                      /* and it is marked as inos's */
    uint32_t fail_next;             /* test: make the next N driver calls fail */
};

/* What a disk says about itself, as it said it: for drivers, before
   blockdev_add. blockdev_set_size: `count` sectors of `sector_size` bytes.
   False (it says so) if no disk can be like that. blockdev_set_model: the
   name, without the spaces at its end, and with a ? for what is not a plain
   character: it is printed, and /proc/volumes has a line per disk. */
#define BLOCKDEV_MAX_SECTORS (1ull << 48)       /* 128 PiB: what ATA can number */
bool blockdev_set_size(struct blockdev *d, uint64_t count, uint32_t sector_size);
void blockdev_set_model(struct blockdev *d, const void *text, size_t length);

/* Register a device (its memory stays the driver's). False if the table
   is full. Disks are also scanned for partitions (partition.c). */
bool blockdev_add(struct blockdev *d);

/* A disk was pulled out: forget it, its partitions, and what the block cache
   has of it. Nothing on it may be mounted any more (storage_disk_removed sees
   to that first). It waits for whoever is still reading or writing. After
   that the driver may add the same struct again for another disk, but never
   free it: somebody may have looked it up just before. Such a late caller
   gets an error. */
void blockdev_remove(struct blockdev *disk);

/* Was the disk that this is, or is a part of, pulled out? */
bool blockdev_gone(const struct blockdev *d);

/* Look one up: by number (0..count-1) or by name. NULL if there is none, also
   for a number in between, whose disk was removed. */
int blockdev_count(void);
struct blockdev *blockdev_get(int index);
struct blockdev *blockdev_find(const char *name);

/* Read or write `count` sectors from sector `lba` of the device, through
   the block cache. False on error (after retries), if the range is
   outside the device, or for a write to a read-only one or one that storage.c
   has not opened for writing (may_write). */
bool blockdev_read(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer);
bool blockdev_write(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer);

/* The same on a disk that nobody opened for writing: only for somebody who asked
   to change these very sectors (the write command, disk_write). */
bool blockdev_write_raw(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer);

/* Make every write so far durable. */
bool blockdev_flush(struct blockdev *d);

/* ---- For the block cache (whole disks only) ---- */

/* A transfer straight to the driver, split to max_sectors, with retries and
   error handling. Returns when it is done. Any address and any range will
   do: what the disk cannot do directly goes through a buffer. */
bool blockdev_transfer(struct blockdev *disk, bool write, uint64_t lba, uint32_t count, void *buffer);

/* A free request, or NULL: at once if !wait, else only if out of memory. */
struct blk_request *blockdev_request_get(struct blockdev *disk, bool wait);
void blockdev_request_put(struct blk_request *r);

/* Add `bytes` at `data` (kernel memory) to a request's pieces. False if it
   does not fit the rules for pieces. */
bool blockdev_request_add(struct blk_request *r, void *data, uint32_t bytes);

/* Send it. A driver that cannot queue does it right here. */
void blockdev_submit(struct blk_request *r);

/* Sleep until it is done (only without `finished`). Returns r->ok. */
bool blockdev_wait(struct blk_request *r);

/* For anyone who sleeps until an interrupt of this disk: sleep a moment, and
   look after a disk that does not answer. `since`: tsc_now() when it began. */
void blockdev_doze(struct blockdev *disk, uint64_t since);

/* For drivers: the disk has finished r. Interrupts may be off. */
void blockdev_complete(struct blk_request *r, bool ok);

/* The whole disk a device is on, and where its sector 0 is there. */
struct blockdev *blockdev_disk(struct blockdev *d, uint64_t *offset);

/* The shell's disk command: every device, its size and its error counts. */
void blockdev_list(void);
void blockdev_show_stat(void);
