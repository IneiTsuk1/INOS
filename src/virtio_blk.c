#include "virtio_blk.h"
#include "blockdev.h"
#include "heap.h"
#include "io.h"
#include "memory.h"
#include "mutex.h"
#include "pci.h"
#include "pmm.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "timer.h"

/* A virtio device talks to the driver through "virtqueues" in memory:
   a table of descriptors (each one a piece of memory: address, length,
   and whether the device writes it), an "available" ring where the
   driver puts the first descriptor of each request, and a "used" ring
   where the device puts it back when the request is done.

   A block request is a chain of three descriptors: a header (read or
   write, and the sector), the data, and one status byte the device fills
   in. This driver sends one request at a time, through a contiguous
   bounce buffer, and polls the used ring for the answer (no interrupt). */

#define VIRTIO_VENDOR      0x1AF4
#define VIRTIO_BLK_LEGACY  0x1001       /* a transitional block device */

/* Legacy registers, in the I/O BAR. */
#define REG_DEVICE_FEATURES 0x00
#define REG_GUEST_FEATURES  0x04
#define REG_QUEUE_ADDRESS   0x08        /* physical page number of the queue */
#define REG_QUEUE_SIZE      0x0C
#define REG_QUEUE_SELECT    0x0E
#define REG_QUEUE_NOTIFY    0x10
#define REG_STATUS          0x12
#define REG_ISR             0x13
#define REG_CAPACITY        0x14        /* device config: sectors, 64 bits */

#define STATUS_ACKNOWLEDGE  1
#define STATUS_DRIVER       2
#define STATUS_DRIVER_OK    4
#define STATUS_FAILED       128

#define FEATURE_RO          (1u << 5)   /* the disk is read-only */
#define FEATURE_FLUSH       (1u << 9)   /* it has a write cache to flush */

#define TYPE_IN    0                    /* read  */
#define TYPE_OUT   1                    /* write */
#define TYPE_FLUSH 4

#define DESC_NEXT  1
#define DESC_WRITE 2                    /* the device writes this piece */
#define AVAIL_NO_INTERRUPT 1

#define BOUNCE_PAGES 16                 /* 64 KiB: 128 sectors per request */
#define MAX_DISKS 4
#define TIMEOUT_TICKS 500               /* 5 s */

struct __attribute__((packed)) vring_desc {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
};

struct __attribute__((packed)) request_header {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
};

struct virtio_disk {
    struct blockdev dev;
    uint16_t io;
    uint16_t queue_size;
    struct vring_desc *desc;
    volatile uint16_t *avail;           /* flags, idx, ring[queue_size] */
    volatile uint16_t *used;            /* flags, idx, then {u32 id, u32 len}[] */
    uint16_t last_used;
    struct request_header *header;      /* in `small`, with the status byte */
    volatile uint8_t *status;
    uint64_t small_phys;
    uint8_t *bounce;
    uint64_t bounce_phys;
    bool flush_supported;
    bool dead;                          /* timed out once: never trusted again */
    struct mutex lock;
};

static struct virtio_disk disks[MAX_DISKS];
static int disk_count;

static uint32_t queue_bytes(uint16_t n, uint32_t *used_offset) {
    uint32_t first = 16u * n + 6 + 2u * n;                  /* descriptors + available ring */
    *used_offset = (first + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    return *used_offset + ((6 + 8u * n + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1));
}

/* Send a request made of `count` descriptors (0, 1, ...) and wait for it. */
static bool submit(struct virtio_disk *v, int count) {
    (void)count;
    uint16_t index = v->avail[1];
    v->avail[2 + index % v->queue_size] = 0;               /* the chain starts at 0 */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    v->avail[1] = (uint16_t)(index + 1);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    outw(v->io + REG_QUEUE_NOTIFY, 0);
    uint64_t start = timer_ticks();
    for (uint32_t spins = 0; v->used[1] == v->last_used; spins++) {
        if (timer_ticks() - start > TIMEOUT_TICKS) {
            kprintf_error("virtio-blk: %s does not answer: giving up on it\n", v->dev.name);
            v->dead = true;
            v->dev.read_only = true;
            return false;
        }
        if (spins < 1000) __asm__ volatile ("pause");
        else thread_yield();                               /* a slow request: let others run */
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    v->last_used++;
    inb(v->io + REG_ISR);                                  /* reading it clears it */
    return *v->status == 0;
}

static bool transfer(struct virtio_disk *v, uint32_t type, uint64_t lba, uint32_t count) {
    v->header->type = type;
    v->header->reserved = 0;
    v->header->sector = lba;
    *v->status = 0xFF;
    v->desc[0] = (struct vring_desc){ v->small_phys, sizeof(struct request_header), DESC_NEXT, 1 };
    if (type == TYPE_FLUSH) {
        v->desc[0].next = 2;
    } else {
        v->desc[1] = (struct vring_desc){ v->bounce_phys, count * SECTOR_SIZE,
                                          (uint16_t)(DESC_NEXT | (type == TYPE_IN ? DESC_WRITE : 0)), 2 };
    }
    v->desc[2] = (struct vring_desc){ v->small_phys + 64, 1, DESC_WRITE, 0 };
    return submit(v, 3);
}

static bool vblk_read(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer) {
    struct virtio_disk *v = d->driver;
    if (v->dead) return false;
    mutex_lock(&v->lock);
    bool ok = transfer(v, TYPE_IN, lba, count);
    if (ok) memcpy(buffer, v->bounce, (size_t)count * SECTOR_SIZE);
    mutex_unlock(&v->lock);
    return ok;
}

static bool vblk_write(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer) {
    struct virtio_disk *v = d->driver;
    if (v->dead) return false;
    mutex_lock(&v->lock);
    memcpy(v->bounce, buffer, (size_t)count * SECTOR_SIZE);
    bool ok = transfer(v, TYPE_OUT, lba, count);
    mutex_unlock(&v->lock);
    return ok;
}

static bool vblk_flush(struct blockdev *d) {
    struct virtio_disk *v = d->driver;
    if (!v->flush_supported) return true;
    if (v->dead) return false;
    mutex_lock(&v->lock);
    bool ok = transfer(v, TYPE_FLUSH, 0, 0);
    mutex_unlock(&v->lock);
    return ok;
}

static const struct blockdev_ops vblk_ops = {
    .read = vblk_read,
    .write = vblk_write,
    .flush = vblk_flush,
    .reset = NULL,              /* a timeout marks the disk dead instead */
};

static bool setup(struct virtio_disk *v, const struct pci_device *pci) {
    v->io = pci_bar_port(pci, 0);
    if (v->io == 0) return false;
    pci_enable(pci);
    outb(v->io + REG_STATUS, 0);                                    /* reset */
    outb(v->io + REG_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER);
    uint32_t features = inl(v->io + REG_DEVICE_FEATURES);
    uint32_t wanted = features & (FEATURE_RO | FEATURE_FLUSH);
    outl(v->io + REG_GUEST_FEATURES, wanted);
    v->flush_supported = wanted & FEATURE_FLUSH;

    outw(v->io + REG_QUEUE_SELECT, 0);
    v->queue_size = inw(v->io + REG_QUEUE_SIZE);
    if (v->queue_size < 3) {
        outb(v->io + REG_STATUS, STATUS_FAILED);
        return false;
    }
    uint32_t used_offset;
    uint32_t bytes = queue_bytes(v->queue_size, &used_offset);
    uint64_t pages = bytes / PAGE_SIZE;
    uint64_t queue = pmm_alloc_contiguous(pages, PAGE_SIZE);
    uint64_t small = pmm_alloc_page();
    uint64_t bounce = pmm_alloc_contiguous(BOUNCE_PAGES, PAGE_SIZE);
    if (!queue || !small || !bounce || queue >> 44) {       /* the address register holds a page number */
        if (queue) pmm_free_contiguous(queue, pages);
        if (small) pmm_free_page(small);
        if (bounce) pmm_free_contiguous(bounce, BOUNCE_PAGES);
        outb(v->io + REG_STATUS, STATUS_FAILED);
        return false;
    }
    uint8_t *q = phys_to_virt(queue);
    memset(q, 0, bytes);
    v->desc = (struct vring_desc *)q;
    v->avail = (volatile uint16_t *)(q + 16u * v->queue_size);
    v->used = (volatile uint16_t *)(q + used_offset);
    v->avail[0] = AVAIL_NO_INTERRUPT;                       /* we poll */
    v->small_phys = small;
    v->header = phys_to_virt(small);
    v->status = (volatile uint8_t *)phys_to_virt(small) + 64;
    v->bounce_phys = bounce;
    v->bounce = phys_to_virt(bounce);
    outl(v->io + REG_QUEUE_ADDRESS, (uint32_t)(queue / PAGE_SIZE));
    outb(v->io + REG_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_DRIVER_OK);

    uint64_t capacity = inl(v->io + REG_CAPACITY) | ((uint64_t)inl(v->io + REG_CAPACITY + 4) << 32);
    int index = (int)(v - disks);
    struct blockdev *d = &v->dev;
    memcpy(d->name, "vd", 2);
    d->name[2] = (char)('a' + index);
    d->name[3] = '\0';
    memcpy(d->model, "virtio-blk", 11);
    d->sectors = capacity;
    d->max_sectors = BOUNCE_PAGES * PAGE_SIZE / SECTOR_SIZE;
    d->ops = &vblk_ops;
    d->driver = v;
    d->read_only = features & FEATURE_RO;
    kprintf("virtio-blk: %s, %lu MiB%s\n", d->name, capacity / 2048,
            d->read_only ? ", read-only" : "");
    return true;
}

int virtio_blk_init(void) {
    struct pci_device pci;
    for (uint16_t i = 0; disk_count < MAX_DISKS; i++) {
        /* pci_find_id finds the first only: walk by class instead
           (mass storage, "other" subclass 0x00 for virtio-blk). */
        if (!pci_find_nth(0x01, 0x00, 0x00, i, &pci)) break;
        if (pci.vendor_id != VIRTIO_VENDOR || pci.device_id != VIRTIO_BLK_LEGACY) continue;
        struct virtio_disk *v = &disks[disk_count];
        if (!setup(v, &pci)) continue;
        disk_count++;
        blockdev_add(&v->dev);
    }
    return disk_count;
}
