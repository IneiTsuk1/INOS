#include "blockdev.h"
#include "bcache.h"
#include "print.h"
#include "string.h"

static struct blockdev *devices[BLOCKDEV_MAX];
static int device_count;

void partition_scan(struct blockdev *disk);     /* partition.c */

bool blockdev_add(struct blockdev *d) {
    int index = __atomic_fetch_add(&device_count, 1, __ATOMIC_SEQ_CST);
    if (index >= BLOCKDEV_MAX) {
        __atomic_fetch_sub(&device_count, 1, __ATOMIC_SEQ_CST);
        kprintf_error("blockdev: no room for %s\n", d->name);
        return false;
    }
    d->index = index;
    devices[index] = d;
    if (d->parent == NULL) partition_scan(d);
    return true;
}

int blockdev_count(void) {
    return device_count;
}

struct blockdev *blockdev_get(int index) {
    return index >= 0 && index < device_count ? devices[index] : NULL;
}

struct blockdev *blockdev_find(const char *name) {
    for (int i = 0; i < device_count; i++) {
        if (strcmp(devices[i]->name, name) == 0) return devices[i];
    }
    return NULL;
}

struct blockdev *blockdev_disk(struct blockdev *d, uint64_t *offset) {
    *offset = 0;
    while (d->parent) {
        *offset += d->start;
        d = d->parent;
    }
    return d;
}

static bool in_range(const struct blockdev *d, uint64_t lba, uint32_t count) {
    return count > 0 && lba < d->sectors && count <= d->sectors - lba;
}

bool blockdev_read(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer) {
    if (d == NULL || !in_range(d, lba, count)) return false;
    uint64_t offset;
    struct blockdev *disk = blockdev_disk(d, &offset);
    bool ok = bcache_read(disk, lba + offset, count, buffer);
    if (ok) __atomic_add_fetch(&d->sectors_read, count, __ATOMIC_RELAXED);
    return ok;
}

bool blockdev_write(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer) {
    if (d == NULL || !in_range(d, lba, count)) return false;
    uint64_t offset;
    struct blockdev *disk = blockdev_disk(d, &offset);
    if (d->read_only || disk->read_only) return false;
    bool ok = bcache_write(disk, lba + offset, count, buffer);
    if (ok) __atomic_add_fetch(&d->sectors_written, count, __ATOMIC_RELAXED);
    return ok;
}

bool blockdev_flush(struct blockdev *d) {
    uint64_t offset;
    struct blockdev *disk = blockdev_disk(d, &offset);
    if (!bcache_flush(disk)) return false;
    return disk->ops->flush == NULL || disk->ops->flush(disk);
}

/* One driver call, tried up to BLOCKDEV_RETRIES times. */
static bool try_transfer(struct blockdev *disk, bool write, uint64_t lba, uint32_t count, void *buffer) {
    for (int attempt = 0; attempt < BLOCKDEV_RETRIES; attempt++) {
        if (attempt > 0) {
            __atomic_add_fetch(&disk->retries, 1, __ATOMIC_RELAXED);
            if (disk->ops->reset) disk->ops->reset(disk);
        }
        bool ok;
        uint32_t fail = __atomic_load_n(&disk->fail_next, __ATOMIC_RELAXED);
        if (fail > 0 && __atomic_compare_exchange_n(&disk->fail_next, &fail, fail - 1, false,
                                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            ok = false;                         /* "disk fail": a made-up error */
        } else {
            ok = write ? disk->ops->write(disk, lba, count, buffer)
                       : disk->ops->read(disk, lba, count, buffer);
        }
        if (ok) return true;
    }
    return false;
}

bool blockdev_transfer(struct blockdev *disk, bool write, uint64_t lba, uint32_t count, void *buffer) {
    if (!in_range(disk, lba, count) || disk->ops == NULL) return false;
    if (write && disk->read_only) return false;
    uint8_t *at = buffer;
    while (count > 0) {
        uint32_t n = count < disk->max_sectors ? count : disk->max_sectors;
        if (!try_transfer(disk, write, lba, n, at)) {
            uint64_t failures = __atomic_add_fetch(&disk->failures, 1, __ATOMIC_RELAXED);
            disk->last_bad_sector = lba;
            kprintf_error("[disk] %s: %s error at sector %lu (%u sectors), after %d tries\n",
                          disk->name, write ? "write" : "read", lba, n, BLOCKDEV_RETRIES);
            if (failures >= BLOCKDEV_MAX_ERRORS && !disk->read_only) {
                disk->read_only = true;
                kprintf_error("[disk] %s: %lu failed transfers: now read-only\n", disk->name, failures);
            }
            return false;
        }
        lba += n;
        count -= n;
        at += (uint64_t)n * SECTOR_SIZE;
    }
    return true;
}

static void pad(size_t used, size_t width) {
    for (size_t i = used; i < width; i++) kprintf(" ");
}

/* One line per device, each figure with its name, so it greps well:
   ata0     32 MiB  read 1234 KiB  written 56 KiB  retries 0  failed 0  QEMU HARDDISK */
void blockdev_list(void) {
    for (int i = 0; i < device_count; i++) {
        struct blockdev *d = devices[i];
        kprintf("%s", d->name);
        pad(strlen(d->name), 8);
        kprintf("%6lu MiB  read %lu KiB  written %lu KiB  retries %lu  failed %lu  ",
                d->sectors / 2048, d->sectors_read / 2, d->sectors_written / 2,
                d->retries, d->failures);
        if (d->parent) kprintf("partition of %s at sector %lu", d->parent->name, d->start);
        else kprintf("%s", d->model);
        if (d->read_only) kprintf(" (read-only)");
        kprintf("\n");
    }
}
