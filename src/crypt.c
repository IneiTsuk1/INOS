#include "crypt.h"
#include "aes.h"
#include "bcache.h"
#include "blockdev.h"
#include "heap.h"
#include "mutex.h"
#include "string.h"
#include "inos/errno.h"

#define CRYPTS_MAX     8
#define PIECE_SECTORS  64           /* encrypted and written in one go: 32 KiB */

static struct crypt {
    struct blockdev dev;            /* never freed, as blockdev.h wants */
    bool taken;
    struct blockdev *under;
    uint64_t start, first;
    struct aes_xts keys;
    /* What is encrypted must not be seen in the cache's own pages, so it is made
       here. There is one buffer, kept for as long as the disk is open: a write that
       failed for want of memory would lose what was written. */
    struct mutex buffer_lock;
    uint8_t *buffer;
} crypts[CRYPTS_MAX];

static void work(const struct crypt *c, bool encrypt, uint64_t lba, uint32_t count, uint8_t *data) {
    uint32_t unit = c->dev.sector_size / SECTOR_SIZE;
    for (uint32_t i = 0; i < count; i += unit) {
        aes_xts_sector(&c->keys, encrypt, c->first + lba + i, data + (size_t)i * SECTOR_SIZE, c->dev.sector_size);
    }
}

/* Straight to the disk: its own cache would only keep the same once more. */
static bool transfer(struct crypt *c, bool write, uint64_t lba, uint32_t count, void *data) {
    uint64_t offset;
    struct blockdev *disk = blockdev_disk(c->under, &offset);
    return blockdev_transfer(disk, write, offset + c->start + lba, count, data);
}

static bool crypt_read(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer) {
    struct crypt *c = d->driver;
    if (!transfer(c, false, lba, count, buffer)) return false;
    work(c, false, lba, count, buffer);
    return true;
}

static bool crypt_write(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer) {
    struct crypt *c = d->driver;
    const uint8_t *from = buffer;
    bool ok = true;
    mutex_lock(&c->buffer_lock);
    while (ok && count > 0) {
        uint32_t n = count < PIECE_SECTORS ? count : PIECE_SECTORS;
        memcpy(c->buffer, from, (size_t)n * SECTOR_SIZE);
        work(c, true, lba, n, c->buffer);
        ok = transfer(c, true, lba, n, c->buffer);
        lba += n;
        count -= n;
        from += (size_t)n * SECTOR_SIZE;
    }
    mutex_unlock(&c->buffer_lock);
    return ok;
}

static bool crypt_flush(struct blockdev *d) {
    return blockdev_flush(((struct crypt *)d->driver)->under);
}

static const struct blockdev_ops ops = { .read = crypt_read, .write = crypt_write, .flush = crypt_flush };

/* So that the compiler does not leave it out. */
static void wipe(void *p, size_t bytes) {
    memset(p, 0, bytes);
    __asm__ volatile("" : : "r"(p) : "memory");
}

int crypt_open(struct blockdev *under, const struct crypt_setup *s, struct blockdev **out) {
    uint32_t unit = s->sector_size / SECTOR_SIZE;
    if (s->sector_size < SECTOR_SIZE || s->sector_size > 4096 || (s->sector_size & (s->sector_size - 1)) ||
        s->sectors == 0 || s->sectors % unit || s->first > UINT64_MAX - s->sectors ||
        s->start >= under->sectors || s->sectors > under->sectors - s->start) return -EINVAL;
    struct crypt *c = NULL;
    for (int i = 0; i < CRYPTS_MAX && c == NULL; i++) if (!crypts[i].taken) c = &crypts[i];
    if (c == NULL) return -ENOSPC;
    uint8_t *buffer = kmalloc(PIECE_SECTORS * SECTOR_SIZE);
    if (buffer == NULL) return -ENOMEM;
    if (!aes_xts_set_key(&c->keys, s->key, s->key_bytes)) {
        kfree(buffer);
        return -EINVAL;
    }
    c->taken = true;
    c->under = under;
    c->start = s->start;
    c->first = s->first;
    c->buffer = buffer;
    uint64_t offset;
    const struct blockdev *disk = blockdev_disk(under, &offset);
    struct blockdev *d = &c->dev;
    memcpy(d->name, "crypt0", 7);
    d->name[5] = (char)('0' + (c - crypts));
    static const char model[] = "Encrypted";
    blockdev_set_model(d, model, sizeof(model) - 1);
    d->sectors = s->sectors;
    d->sector_size = s->sector_size;
    d->max_sectors = BLK_MAX_SECTORS;
    d->ops = &ops;
    d->driver = c;
    d->no_interrupt = true;
    d->removable = disk->removable;
    /* The disk's cache may have some of what is about to be read past it and changed. */
    blockdev_flush(under);
    bcache_drop();
    if (!blockdev_add(d)) {
        crypt_close(d);
        return -ENOMEM;
    }
    d->read_only = s->read_only || disk->read_only;     /* (a disk's own field: blockdev_remove clears it) */
    *out = d;
    return 0;
}

void crypt_close(struct blockdev *d) {
    struct crypt *c = d->driver;
    if (d->requests) {                                  /* blockdev_add made them */
        if (!d->gone) blockdev_flush(d);
        blockdev_remove(d);
        bcache_drop();                                  /* see above */
    }
    wipe(&c->keys, sizeof(c->keys));
    wipe(c->buffer, PIECE_SECTORS * SECTOR_SIZE);
    kfree(c->buffer);
    c->buffer = NULL;
    c->under = NULL;
    c->taken = false;
}

struct blockdev *crypt_under(const struct blockdev *d) {
    return d->ops == &ops ? ((const struct crypt *)d->driver)->under : NULL;
}
