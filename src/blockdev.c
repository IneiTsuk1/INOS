#include "blockdev.h"
#include "bcache.h"
#include "devices.h"
#include "dma.h"
#include "heap.h"
#include "memory.h"
#include "print.h"
#include "string.h"
#include "tsc.h"
#include "vmm.h"

static struct blockdev *devices[BLOCKDEV_MAX];     /* NULL: free, or its disk was removed */
static int device_count;                            /* entries that were ever used */
static struct lock table_lock;                      /* for changing the two */

void partition_scan(struct blockdev *disk);     /* partition.c */

/* A whole disk's requests. */
static bool make_requests(struct blockdev *d) {
    if (d->sector_size < SECTOR_SIZE) d->sector_size = SECTOR_SIZE;
    if (d->max_sectors > BLK_MAX_SECTORS) d->max_sectors = BLK_MAX_SECTORS;
    if (d->ops->submit == NULL) d->depth = 4;       /* each is done as it is sent */
    if (d->depth < 1) d->depth = 1;
    d->requests = kmalloc((size_t)d->depth * sizeof(*d->requests));
    if (d->requests == NULL) return false;
    memset(d->requests, 0, (size_t)d->depth * sizeof(*d->requests));
    for (int i = d->depth - 1; i >= 0; i--) {
        d->requests[i].disk = d;
        d->requests[i].slot = i;
        d->requests[i].next = d->free_requests;
        d->free_requests = &d->requests[i];
    }
    return true;
}

static void drop_requests(struct blockdev *d) {
    kfree(d->requests);
    d->requests = d->free_requests = NULL;
}

bool blockdev_set_size(struct blockdev *d, uint64_t count, uint32_t sector_size) {
    bool good = sector_size >= SECTOR_SIZE && sector_size <= PAGE_SIZE && (sector_size & (sector_size - 1)) == 0;
    if (!good || count == 0 || count > BLOCKDEV_MAX_SECTORS / (sector_size / SECTOR_SIZE)) {
        kprintf_error("blockdev: a disk of %lu sectors of %u bytes (%s): not used\n", count, sector_size,
                      d->model[0] ? d->model : "no name");
        return false;
    }
    d->sector_size = sector_size;
    d->sectors = count * (sector_size / SECTOR_SIZE);
    return true;
}

void blockdev_set_model(struct blockdev *d, const void *text, size_t length) {
    const uint8_t *from = text;
    if (length >= sizeof(d->model)) length = sizeof(d->model) - 1;
    size_t n = 0;
    while (n < length && from[n] != '\0') {
        d->model[n] = from[n] >= ' ' && from[n] <= '~' ? (char)from[n] : '?';
        n++;
    }
    while (n > 0 && d->model[n - 1] == ' ') n--;
    d->model[n] = '\0';
}

bool blockdev_add(struct blockdev *d) {
    if (d->parent == NULL && !make_requests(d)) {
        kprintf_error("blockdev: no memory for %s\n", d->name);
        return false;
    }
    lock_acquire(&table_lock);
    int index = 0;
    while (index < BLOCKDEV_MAX && devices[index] != NULL) index++;
    if (index < BLOCKDEV_MAX) {
        d->index = index;
        __atomic_store_n(&d->gone, false, __ATOMIC_SEQ_CST);
        __atomic_store_n(&devices[index], d, __ATOMIC_RELEASE);
        if (index >= device_count) __atomic_store_n(&device_count, index + 1, __ATOMIC_RELEASE);
    }
    lock_release(&table_lock);
    if (index == BLOCKDEV_MAX) {
        kprintf_error("blockdev: no room for %s\n", d->name);
        if (d->parent == NULL) drop_requests(d);
        return false;
    }
    if (d->parent == NULL) partition_scan(d);
    devices_changed();
    return true;
}

/* ---- Disks that are pulled out ---------------------------------------------- */

/* Begin to work on a disk: false if it is gone. Counting first and looking
   then, while blockdev_remove does it the other way round, means that one of
   the two sees the other. */
static bool enter(struct blockdev *disk) {
    __atomic_add_fetch(&disk->users, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&disk->gone, __ATOMIC_SEQ_CST)) return true;
    __atomic_sub_fetch(&disk->users, 1, __ATOMIC_SEQ_CST);
    return false;
}

static void leave(struct blockdev *disk) {
    __atomic_sub_fetch(&disk->users, 1, __ATOMIC_SEQ_CST);
}

bool blockdev_gone(const struct blockdev *d) {
    while (d->parent) d = d->parent;
    return __atomic_load_n(&d->gone, __ATOMIC_SEQ_CST);
}

static bool all_requests_free(struct blockdev *disk) {
    int count = 0;
    lock_acquire(&disk->queue_lock);
    for (const struct blk_request *r = disk->free_requests; r; r = r->next) count++;
    lock_release(&disk->queue_lock);
    return count == disk->depth;
}

void blockdev_remove(struct blockdev *disk) {
    __atomic_store_n(&disk->gone, true, __ATOMIC_SEQ_CST);
    /* From here on nobody new gets in, and who is inside fails soon. Then the
       flusher may still have some of its blocks, until the cache has let go
       of them all. */
    while (__atomic_load_n(&disk->users, __ATOMIC_SEQ_CST) > 0) thread_sleep(1);
    bcache_forget_disk(disk);
    while (!all_requests_free(disk)) thread_sleep(1);

    lock_acquire(&table_lock);
    for (int i = 0; i < device_count; i++) {
        struct blockdev *d = devices[i];
        if (d == NULL || (d != disk && d->parent != disk)) continue;
        __atomic_store_n(&devices[i], NULL, __ATOMIC_RELEASE);
        d->sectors_read = d->sectors_written = d->moved_in = d->moved_out = d->retries = d->failures = d->completed = 0;
        d->last_bad_sector = 0;
        d->most_active = 0;
        d->fail_next = 0;
        d->read_only = d->may_write = d->ours = false;
        d->holds[0] = '\0';
        __atomic_store_n(&d->index, -1, __ATOMIC_RELEASE);  /* partition.c may use it again */
    }
    lock_release(&table_lock);
    devices_changed();
    drop_requests(disk);
}

int blockdev_count(void) {
    return __atomic_load_n(&device_count, __ATOMIC_ACQUIRE);
}

struct blockdev *blockdev_get(int index) {
    return index >= 0 && index < blockdev_count() ? __atomic_load_n(&devices[index], __ATOMIC_ACQUIRE) : NULL;
}

struct blockdev *blockdev_find(const char *name) {
    for (int i = 0; i < blockdev_count(); i++) {
        struct blockdev *d = blockdev_get(i);
        if (d && strcmp(d->name, name) == 0) return d;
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
    if (!enter(disk)) return false;
    bool ok = bcache_read(disk, lba + offset, count, buffer);
    leave(disk);
    if (ok) __atomic_add_fetch(&d->sectors_read, count, __ATOMIC_RELAXED);
    return ok;
}

bool blockdev_write(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer) {
    return d != NULL && d->may_write && blockdev_write_raw(d, lba, count, buffer);
}

bool blockdev_write_raw(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer) {
    if (d == NULL || !in_range(d, lba, count)) return false;
    uint64_t offset;
    struct blockdev *disk = blockdev_disk(d, &offset);
    if (d->read_only || disk->read_only || !enter(disk)) return false;
    bool ok = bcache_write(disk, lba + offset, count, buffer);
    leave(disk);
    if (ok) __atomic_add_fetch(&d->sectors_written, count, __ATOMIC_RELAXED);
    return ok;
}

/* The disk did this much. */
static void count_moved(struct blockdev *disk, bool write, uint32_t count) {
    __atomic_add_fetch(write ? &disk->moved_out : &disk->moved_in, count, __ATOMIC_RELAXED);
}

/* For programs, /proc/stat: a line for each whole disk, in kB. */
void blockdev_show_stat(void) {
    for (int i = 0; i < blockdev_count(); i++) {
        const struct blockdev *d = blockdev_get(i);
        if (d == NULL || d->parent) continue;
        kprintf("disk %s %lu %lu\n", d->name, __atomic_load_n(&d->moved_in, __ATOMIC_RELAXED) / 2,
                __atomic_load_n(&d->moved_out, __ATOMIC_RELAXED) / 2);
    }
}

/* ---- Requests (item 82) --------------------------------------------------- */

struct blk_request *blockdev_request_get(struct blockdev *disk, bool wait) {
    struct thread *me = thread_current();
    uint64_t start = tsc_now();
    lock_acquire(&disk->queue_lock);
    while (disk->free_requests == NULL && wait) {
        wait_queue_add(&disk->queue_waiters, me);
        lock_release(&disk->queue_lock);
        blockdev_doze(disk, start);
        lock_acquire(&disk->queue_lock);
        wait_queue_remove(&disk->queue_waiters, me);
    }
    struct blk_request *r = disk->free_requests;
    if (r) disk->free_requests = r->next;
    lock_release(&disk->queue_lock);
    if (r == NULL) return NULL;
    r->pieces = r->items = 0;
    r->finished = NULL;
    r->waiter = NULL;
    r->ok = r->done = r->reachable = false;
    return r;
}

void blockdev_request_put(struct blk_request *r) {
    struct blockdev *disk = r->disk;
    lock_acquire(&disk->queue_lock);
    r->next = disk->free_requests;
    disk->free_requests = r;
    wait_queue_wake_all(&disk->queue_waiters);
    lock_release(&disk->queue_lock);
}

bool blockdev_request_add(struct blk_request *r, void *data, uint32_t bytes) {
    uint64_t virt = (uint64_t)data;
    if ((virt & 3) || (r->pieces > 0 && (virt & (PAGE_SIZE - 1)))) return false;
    if (r->pieces > 0) {
        const struct blk_piece *last = &r->piece[r->pieces - 1];
        if ((last->phys + last->bytes) & (PAGE_SIZE - 1)) return false;
    }
    while (bytes > 0) {
        uint32_t chunk = PAGE_SIZE - (uint32_t)(virt & (PAGE_SIZE - 1));
        if (chunk > bytes) chunk = bytes;
        uint64_t phys = vmm_translate(virt);
        if (phys == 0 || r->pieces == BLK_MAX_PIECES) return false;
        r->piece[r->pieces++] = (struct blk_piece){ phys, chunk };
        virt += chunk;
        bytes -= chunk;
    }
    return true;
}

/* do_now's request, a page at a time: slower, but it needs no memory. A write that
   failed for want of some would make a file system read-only. */
static bool do_pieces(struct blockdev *d, struct blk_request *r) {
    for (int i = 0; i < r->pieces; i++) if (r->piece[i].bytes % SECTOR_SIZE) return false;
    uint64_t lba = r->lba;
    for (int i = 0; i < r->pieces; i++) {
        uint32_t count = r->piece[i].bytes / SECTOR_SIZE;
        void *data = phys_to_virt(r->piece[i].phys);
        if (!(r->op == BLK_WRITE ? d->ops->write(d, lba, count, data) : d->ops->read(d, lba, count, data))) return false;
        lba += count;
    }
    return true;
}

/* For a driver that cannot queue: do it now. Its buffer must be one block
   of kernel memory, which several pages from here and there are not. */
static bool do_now(struct blockdev *d, struct blk_request *r) {
    if (r->op == BLK_FLUSH) return d->ops->flush == NULL || d->ops->flush(d);
    uint8_t *buffer = r->pieces == 1 ? phys_to_virt(r->piece[0].phys)
                                     : kmalloc((size_t)r->count * SECTOR_SIZE);
    if (buffer == NULL) return do_pieces(d, r);
    bool write = r->op == BLK_WRITE;
    if (r->pieces > 1 && write) {
        for (int i = 0, at = 0; i < r->pieces; at += (int)r->piece[i++].bytes) {
            memcpy(buffer + at, phys_to_virt(r->piece[i].phys), r->piece[i].bytes);
        }
    }
    bool ok = write ? d->ops->write(d, r->lba, r->count, buffer) : d->ops->read(d, r->lba, r->count, buffer);
    if (r->pieces > 1) {
        for (int i = 0, at = 0; ok && !write && i < r->pieces; at += (int)r->piece[i++].bytes) {
            memcpy(phys_to_virt(r->piece[i].phys), buffer + at, r->piece[i].bytes);
        }
        kfree(buffer);
    }
    return ok;
}

/* "disk fail DEV N": should this call fail? */
static bool made_to_fail(struct blockdev *disk) {
    uint32_t fail = __atomic_load_n(&disk->fail_next, __ATOMIC_RELAXED);
    while (fail > 0) {
        if (__atomic_compare_exchange_n(&disk->fail_next, &fail, fail - 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return true;
    }
    return false;
}

/* Let the disk's controller reach the request's memory. */
static bool allow_pieces(struct blk_request *r) {
    struct device_guard *g = r->disk->guard;
    if (g == NULL || r->op == BLK_FLUSH) return true;
    for (int i = 0; i < r->pieces; i++) {
        if (dma_allow(g, r->piece[i].phys, r->piece[i].bytes, r->op == BLK_READ)) continue;
        while (i-- > 0) dma_forbid(g, r->piece[i].phys, r->piece[i].bytes);
        dma_flush(g);
        return false;
    }
    r->reachable = true;
    return true;
}

static void forbid_pieces(struct blk_request *r) {
    struct device_guard *g = r->disk->guard;
    for (int i = 0; i < r->pieces; i++) dma_forbid(g, r->piece[i].phys, r->piece[i].bytes);
    dma_flush(g);
    r->reachable = false;
}

void blockdev_submit(struct blk_request *r) {
    struct blockdev *disk = r->disk;
    struct thread *me = thread_current();
    bool alone = r->op == BLK_FLUSH && disk->flush_alone;
    uint64_t start = tsc_now();
    lock_acquire(&disk->queue_lock);
    /* A flush that wants the disk to itself first keeps new requests out,
       then waits for those that are on their way. */
    for (bool mine = false;;) {
        if (alone && !disk->alone) disk->alone = mine = true;
        if (mine ? disk->active == 0 : !disk->alone) break;
        wait_queue_add(&disk->queue_waiters, me);
        lock_release(&disk->queue_lock);
        blockdev_doze(disk, start);
        lock_acquire(&disk->queue_lock);
        wait_queue_remove(&disk->queue_waiters, me);
    }
    disk->active++;
    if (disk->active > disk->most_active) disk->most_active = disk->active;
    lock_release(&disk->queue_lock);

    if (disk->gone || made_to_fail(disk) || !allow_pieces(r)) blockdev_complete(r, false);
    else if (disk->ops->submit) disk->ops->submit(disk, r);
    else blockdev_complete(r, do_now(disk, r));
}

void blockdev_complete(struct blk_request *r, bool ok) {
    struct blockdev *disk = r->disk;
    if (r->reachable) forbid_pieces(r);     /* before anyone uses the memory again */
    if (ok && r->op != BLK_FLUSH) count_moved(disk, r->op == BLK_WRITE, r->count);
    lock_acquire(&disk->queue_lock);
    disk->active--;
    disk->completed++;
    if (r->op == BLK_FLUSH && disk->flush_alone) disk->alone = false;
    if (disk->flush_alone) wait_queue_wake_all(&disk->queue_waiters);
    r->ok = ok;
    void (*finished)(struct blk_request *) = r->finished;
    if (finished == NULL) {
        /* The waiter may take the request back as soon as `done` is set, so
           that and the wake-up happen under the lock it looks with. */
        r->done = true;
        if (r->waiter) thread_unblock(r->waiter);
    }
    lock_release(&disk->queue_lock);
    if (finished) finished(r);
}

void blockdev_doze(struct blockdev *disk, uint64_t since) {
    const struct blockdev_ops *ops = disk->ops;
    if (disk->no_interrupt || !thread_block_timeout(20 * 1000000ull)) {
        /* No interrupt, or none for 20 ms: look for ourselves. */
        if (ops->poll) ops->poll(disk);
        if (disk->no_interrupt) thread_yield();
    }
    if (ops->give_up && tsc_to_us(tsc_now() - since) > BLOCKDEV_TIMEOUT_MS * 1000ull) ops->give_up(disk);
}

bool blockdev_wait(struct blk_request *r) {
    struct blockdev *disk = r->disk;
    uint64_t start = tsc_now();
    lock_acquire(&disk->queue_lock);
    r->waiter = thread_current();
    while (!r->done) {
        lock_release(&disk->queue_lock);
        blockdev_doze(disk, start);
        lock_acquire(&disk->queue_lock);
    }
    lock_release(&disk->queue_lock);
    return r->ok;
}

static bool flush(struct blockdev *disk) {
    if (!bcache_flush(disk)) return false;
    if (disk->ops->submit == NULL && disk->ops->flush == NULL) return true;
    struct blk_request *r = blockdev_request_get(disk, true);
    if (r == NULL) return false;
    r->op = BLK_FLUSH;
    r->lba = r->count = 0;
    blockdev_submit(r);
    bool ok = blockdev_wait(r);
    blockdev_request_put(r);
    return ok;
}

bool blockdev_flush(struct blockdev *d) {
    uint64_t offset;
    struct blockdev *disk = blockdev_disk(d, &offset);
    if (!enter(disk)) return false;
    bool ok = flush(disk);
    leave(disk);
    return ok;
}

/* One command, tried up to BLOCKDEV_RETRIES times. `buffer` fits the rules
   for pieces. */
static bool try_transfer(struct blockdev *disk, bool write, uint64_t lba, uint32_t count, void *buffer) {
    for (int attempt = 0; attempt < BLOCKDEV_RETRIES && !disk->gone; attempt++) {
        if (attempt > 0) {
            __atomic_add_fetch(&disk->retries, 1, __ATOMIC_RELAXED);
            if (disk->ops->reset) disk->ops->reset(disk);
        }
        bool ok;
        if (disk->ops->submit == NULL) {
            ok = !made_to_fail(disk) && (write ? disk->ops->write(disk, lba, count, buffer)
                                               : disk->ops->read(disk, lba, count, buffer));
            if (ok) count_moved(disk, write, count);
        } else {
            struct blk_request *r = blockdev_request_get(disk, true);
            if (r == NULL) return false;
            r->op = write ? BLK_WRITE : BLK_READ;
            r->lba = lba;
            r->count = count;
            ok = blockdev_request_add(r, buffer, count * SECTOR_SIZE);
            if (ok) {
                blockdev_submit(r);
                ok = blockdev_wait(r);
            }
            blockdev_request_put(r);
        }
        if (ok) return true;
    }
    return false;
}

static bool transfer_direct(struct blockdev *disk, bool write, uint64_t lba, uint32_t count, void *buffer) {
    uint8_t *at = buffer;
    while (count > 0) {
        uint32_t n = count < disk->max_sectors ? count : disk->max_sectors;
        if (!try_transfer(disk, write, lba, n, at)) {
            if (disk->gone) return false;       /* no fault of the disk's, and said elsewhere */
            uint64_t failures = __atomic_add_fetch(&disk->failures, 1, __ATOMIC_RELAXED);
            disk->last_bad_sector = lba;
            kprintf_error("[disk] %s: %s error at sector %lu (%u sectors), after %d tries\n",
                          disk->name, write ? "write" : "read", lba, n, BLOCKDEV_RETRIES);
            if (failures >= BLOCKDEV_MAX_ERRORS && !disk->read_only) {
                disk->read_only = true;
                devices_changed();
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

/* A transfer the disk cannot do as asked: the memory is not on a multiple
   of 4, or the range covers only part of a sector of a disk with bigger ones
   (item 88). Through a buffer of whole disk sectors, a page at a time; to
   write part of one, the rest of it is read first. */
static bool transfer_bounced(struct blockdev *disk, bool write, uint64_t lba, uint32_t count, uint8_t *buffer) {
    uint32_t unit = disk->sector_size / SECTOR_SIZE;
    uint8_t *page = kmalloc(PAGE_SIZE);
    if (page == NULL) return false;
    bool ok = true;
    while (ok && count > 0) {
        uint32_t skip = (uint32_t)(lba % unit);
        uint32_t n = PAGE_SIZE / SECTOR_SIZE - skip;
        if (n > count) n = count;
        uint32_t whole = (skip + n + unit - 1) / unit * unit;
        if (!write) {
            ok = transfer_direct(disk, false, lba - skip, whole, page);
            if (ok) memcpy(buffer, page + skip * SECTOR_SIZE, n * SECTOR_SIZE);
        } else if (skip == 0 && whole == n) {
            memcpy(page, buffer, n * SECTOR_SIZE);
            ok = transfer_direct(disk, true, lba, n, page);
        } else {
            mutex_lock(&disk->rmw_lock);
            ok = transfer_direct(disk, false, lba - skip, whole, page);
            if (ok) {
                memcpy(page + skip * SECTOR_SIZE, buffer, n * SECTOR_SIZE);
                ok = transfer_direct(disk, true, lba - skip, whole, page);
            }
            mutex_unlock(&disk->rmw_lock);
        }
        lba += n;
        count -= n;
        buffer += (uint64_t)n * SECTOR_SIZE;
    }
    kfree(page);
    return ok;
}

bool blockdev_transfer(struct blockdev *disk, bool write, uint64_t lba, uint32_t count, void *buffer) {
    if (!in_range(disk, lba, count) || disk->ops == NULL || disk->gone) return false;
    if (write && disk->read_only) return false;
    uint32_t unit = disk->sector_size / SECTOR_SIZE;
    if (((uint64_t)buffer & 3) || (lba | count) % unit) return transfer_bounced(disk, write, lba, count, buffer);
    return transfer_direct(disk, write, lba, count, buffer);
}

static void pad(size_t used, size_t width) {
    for (size_t i = used; i < width; i++) kprintf(" ");
}

/* One line per device, each figure with its name, so it greps well:
   ata0     32 MiB  read 1234 KiB  written 56 KiB  retries 0  failed 0  QEMU HARDDISK */
void blockdev_list(void) {
    for (int i = 0; i < blockdev_count(); i++) {
        struct blockdev *d = blockdev_get(i);
        if (d == NULL) continue;
        kprintf("%s", d->name);
        pad(strlen(d->name), 8);
        kprintf("%6lu MiB  read %lu KiB  written %lu KiB  retries %lu  failed %lu  ",
                d->sectors / 2048, d->sectors_read / 2, d->sectors_written / 2,
                d->retries, d->failures);
        if (d->parent) kprintf("partition of %s at sector %lu", d->parent->name, d->start);
        else kprintf("%s", d->model);
        if (d->sector_size > SECTOR_SIZE) kprintf(", %u-byte sectors", d->sector_size);
        if (d->ops && d->ops->submit) {
            kprintf(", queue %d (most used %d, %s)", d->depth, d->most_active,
                    d->no_interrupt ? "polled" : "interrupts");
        }
        if (d->read_only) kprintf(" (read-only)");
        kprintf("\n");
    }
}
