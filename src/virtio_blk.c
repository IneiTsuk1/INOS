#include "virtio_blk.h"
#include "blockdev.h"
#include "devguard.h"
#include "dma.h"
#include "io.h"
#include "lock.h"
#include "memory.h"
#include "msi.h"
#include "pci.h"
#include "print.h"
#include "storage.h"
#include "string.h"

/* A virtio device talks to the driver through "virtqueues" in memory:
   a table of descriptors (each one a piece of memory: address, length,
   and whether the device writes it), an "available" ring where the
   driver puts the first descriptor of each request, and a "used" ring
   where the device puts it back when the request is done.

   A block request is a chain of three descriptors: a header (read or
   write, and the sector), a descriptor for each piece of the data, and one
   status byte the device fills in. Up to 32 requests are in the queue at
   once (item 82): each keeps its chain in an "indirect" table of its own,
   which takes only one place in the ring. The device interrupts (MSI-X)
   when it has put requests in the used ring. */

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
/* With MSI-X on, two more registers come here, and move what follows. */
#define REG_CONFIG_VECTOR   0x14        /* which table entry says "config changed" */
#define REG_QUEUE_VECTOR    0x16        /* and which says "the used ring moved" */
#define NO_VECTOR           0xFFFF
/* The device's own part: at 0x14, or 0x18 with MSI-X. */
#define CONFIG_CAPACITY     0           /* sectors of 512 bytes, 64 bits */
#define CONFIG_BLOCK_SIZE   20          /* the disk's own sector size, 32 bits */

#define STATUS_ACKNOWLEDGE  1
#define STATUS_DRIVER       2
#define STATUS_DRIVER_OK    4
#define STATUS_FAILED       128

#define FEATURE_RO          (1u << 5)   /* the disk is read-only */
#define FEATURE_BLOCK_SIZE  (1u << 6)   /* it says how big its sectors are */
#define FEATURE_FLUSH       (1u << 9)   /* it has a write cache to flush */
#define FEATURE_INDIRECT    (1u << 28)  /* a chain may be in a table of its own */

#define TYPE_IN    0                    /* read  */
#define TYPE_OUT   1                    /* write */
#define TYPE_FLUSH 4

#define DESC_NEXT  1
#define DESC_WRITE 2                    /* the device writes this piece */
#define DESC_INDIRECT 4                 /* it points at a table of descriptors */
#define AVAIL_NO_INTERRUPT 1

#define MAX_DISKS 4
#define MAX_REQUESTS 32
#define CHAIN_MAX (BLK_MAX_PIECES + 2)  /* header, data, status */
#define SLOT_BYTES 1024                 /* what each request has in memory: */
#define SLOT_HEADER 0                   /*   its header, */
#define SLOT_STATUS 16                  /*   its status byte, */
#define SLOT_TABLE  32                  /*   and its indirect table */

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

_Static_assert(SLOT_TABLE + CHAIN_MAX * sizeof(struct vring_desc) <= SLOT_BYTES, "a request's memory fits in its slot");
_Static_assert(sizeof(struct vring_desc) == 16, "descriptors are 16 bytes");

struct virtio_disk {
    struct blockdev dev;
    uint16_t io;
    uint16_t queue_size;                /* a power of two */
    struct device_guard *guard;
    struct vring_desc *desc;
    volatile uint16_t *avail;           /* flags, idx, ring[queue_size] */
    volatile uint16_t *used;            /* flags, idx, then {u32 id, u32 len}[] */
    uint16_t last_used;
    bool indirect;
    uint8_t *slots;                     /* SLOT_BYTES per request */
    uint64_t slots_phys;
    struct blk_request *sent[MAX_REQUESTS];     /* in the queue now, by slot */
    bool flush_supported;
    bool dead;                          /* timed out once: never trusted again */
    struct lock lock;                   /* guards the rings and `sent` */
};

static struct virtio_disk disks[MAX_DISKS];
static int disk_count;

static uint32_t queue_bytes(uint16_t n, uint32_t *used_offset) {
    uint32_t first = 16u * n + 6 + 2u * n;                  /* descriptors + available ring */
    *used_offset = (first + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    return *used_offset + ((6 + 8u * n + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1));
}

/* Where slot n's chain starts in the ring: with indirect tables a request
   takes one descriptor there, else a whole run of them. */
static uint16_t ring_start(const struct virtio_disk *v, int slot) {
    return (uint16_t)(v->indirect ? slot : slot * CHAIN_MAX);
}

/* The first descriptor of a chain in the used ring gives its slot back; -1 if
   no chain starts there. The number is the device's: any 32 bits. */
static int slot_of(const struct virtio_disk *v, uint32_t id) {
    if (!v->indirect) {
        if (id % CHAIN_MAX) return -1;
        id /= CHAIN_MAX;
    }
    return id < (uint32_t)v->dev.depth ? (int)id : -1;
}

static void vblk_submit(struct blockdev *d, struct blk_request *r) {
    struct virtio_disk *v = d->driver;
    uint8_t *slot = v->slots + (size_t)r->slot * SLOT_BYTES;
    uint64_t slot_phys = v->slots_phys + (uint64_t)r->slot * SLOT_BYTES;
    struct request_header *header = (struct request_header *)(slot + SLOT_HEADER);
    if (r->op == BLK_FLUSH && !v->flush_supported) {
        blockdev_complete(r, true);
        return;
    }
    header->type = r->op == BLK_READ ? TYPE_IN : r->op == BLK_WRITE ? TYPE_OUT : TYPE_FLUSH;
    header->reserved = 0;
    header->sector = r->op == BLK_FLUSH ? 0 : r->lba;
    slot[SLOT_STATUS] = 0xFF;

    /* The chain. In an indirect table `next` counts from the table's start,
       in the ring from the ring's. */
    uint16_t first = ring_start(v, r->slot), base = v->indirect ? 0 : first;
    struct vring_desc *chain = v->indirect ? (struct vring_desc *)(slot + SLOT_TABLE) : &v->desc[first];
    int n = 0;
    chain[n++] = (struct vring_desc){ slot_phys + SLOT_HEADER, sizeof(*header), DESC_NEXT, (uint16_t)(base + 1) };
    for (int i = 0; r->op != BLK_FLUSH && i < r->pieces; i++, n++) {
        chain[n] = (struct vring_desc){ r->piece[i].phys, r->piece[i].bytes,
                                        (uint16_t)(DESC_NEXT | (r->op == BLK_READ ? DESC_WRITE : 0)),
                                        (uint16_t)(base + n + 1) };
    }
    chain[n++] = (struct vring_desc){ slot_phys + SLOT_STATUS, 1, DESC_WRITE, 0 };
    if (v->indirect) {
        v->desc[first] = (struct vring_desc){ slot_phys + SLOT_TABLE, (uint32_t)n * sizeof(struct vring_desc),
                                              DESC_INDIRECT, 0 };
    }

    lock_acquire(&v->lock);
    if (v->dead) {
        lock_release(&v->lock);
        blockdev_complete(r, false);
        return;
    }
    v->sent[r->slot] = r;
    uint16_t index = v->avail[1];
    v->avail[2 + index % v->queue_size] = first;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    v->avail[1] = (uint16_t)(index + 1);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    outw(v->io + REG_QUEUE_NOTIFY, 0);
    lock_release(&v->lock);
}

static void vblk_give_up(struct blockdev *d);

/* Complete what the device has put in the used ring. It cannot have put more
   there than it holds: then its count is nonsense, and so is the rest. */
static void vblk_poll(struct blockdev *d) {
    struct virtio_disk *v = d->driver;
    struct blk_request *done = NULL;
    bool nonsense = false;
    lock_acquire(&v->lock);
    for (int n = 0; n < v->queue_size && !v->dead; n++) {
        uint16_t waiting = (uint16_t)(v->used[1] - v->last_used);
        nonsense = waiting > v->queue_size;
        if (waiting == 0 || nonsense) break;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        volatile uint32_t *element = (volatile uint32_t *)&v->used[2] + 2 * (v->last_used % v->queue_size);
        int slot = slot_of(v, element[0]);
        v->last_used++;
        if (slot < 0 || v->sent[slot] == NULL) {
            guard_strike(v->guard, "finished a request that nobody made");
            continue;
        }
        struct blk_request *r = v->sent[slot];
        v->sent[slot] = NULL;
        r->next = done;
        done = r;
    }
    lock_release(&v->lock);
    while (done) {
        struct blk_request *r = done;
        done = r->next;
        blockdev_complete(r, v->slots[(size_t)r->slot * SLOT_BYTES + SLOT_STATUS] == 0);
    }
    if (nonsense) {
        guard_strike(v->guard, "finished more requests than its queue holds");
        vblk_give_up(d);
    }
}

static void vblk_interrupt(void *disk) {
    vblk_poll(&((struct virtio_disk *)disk)->dev);
}

static void vblk_give_up(struct blockdev *d) {
    struct virtio_disk *v = d->driver;
    struct blk_request *lost[MAX_REQUESTS];
    lock_acquire(&v->lock);
    bool first = !v->dead;
    v->dead = true;
    d->read_only = true;
    outb(v->io + REG_STATUS, 0);                    /* a reset device touches no memory */
    memcpy(lost, v->sent, sizeof(lost));
    memset(v->sent, 0, sizeof(v->sent));
    lock_release(&v->lock);
    if (first) kprintf_error("virtio-blk: %s does not answer as it should: giving up on it\n", d->name);
    for (int i = 0; i < MAX_REQUESTS; i++) if (lost[i]) blockdev_complete(lost[i], false);
}

static const struct blockdev_ops vblk_ops = {
    .submit = vblk_submit,
    .poll = vblk_poll,
    .give_up = vblk_give_up,        /* no reset: a timeout marks the disk dead instead */
};

static void vblk_lost(void *disk) {
    storage_disk_lost(&((struct virtio_disk *)disk)->dev);
}

static bool setup(struct virtio_disk *v, const struct pci_device *pci) {
    v->io = pci_bar_port(pci, 0);
    if (v->io == 0) return false;
    v->guard = guard_add(pci, "virtio-blk");
    if (v->guard == NULL) return false;
    pci_enable(pci);
    outb(v->io + REG_STATUS, 0);                                    /* reset */
    outb(v->io + REG_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER);
    uint32_t features = inl(v->io + REG_DEVICE_FEATURES);
    uint32_t wanted = features & (FEATURE_RO | FEATURE_BLOCK_SIZE | FEATURE_FLUSH | FEATURE_INDIRECT);
    outl(v->io + REG_GUEST_FEATURES, wanted);
    v->flush_supported = wanted & FEATURE_FLUSH;
    v->indirect = wanted & FEATURE_INDIRECT;

    outw(v->io + REG_QUEUE_SELECT, 0);
    v->queue_size = inw(v->io + REG_QUEUE_SIZE);
    int depth = v->indirect ? v->queue_size : v->queue_size / CHAIN_MAX;
    if (depth > MAX_REQUESTS) depth = MAX_REQUESTS;
    if (depth < 2 || (v->queue_size & (v->queue_size - 1))) {
        outb(v->io + REG_STATUS, STATUS_FAILED);
        return false;
    }
    uint32_t used_offset;
    uint32_t bytes = queue_bytes(v->queue_size, &used_offset);
    uint64_t pages = bytes / PAGE_SIZE;
    uint64_t slot_pages = align_up((uint64_t)depth * SLOT_BYTES) / PAGE_SIZE;
    uint64_t queue = 0, slots = 0;
    uint8_t *q = dma_alloc(v->guard, pages, PAGE_SIZE, &queue);
    v->slots = dma_alloc(v->guard, slot_pages, PAGE_SIZE, &slots);
    if (!q || !v->slots || queue >> 44) {                   /* the address register holds a page number */
        if (q) dma_free(v->guard, queue, pages);
        if (v->slots) dma_free(v->guard, slots, slot_pages);
        outb(v->io + REG_STATUS, STATUS_FAILED);
        return false;
    }
    v->desc = (struct vring_desc *)q;
    v->avail = (volatile uint16_t *)(q + 16u * v->queue_size);
    v->used = (volatile uint16_t *)(q + used_offset);
    v->slots_phys = slots;
    outl(v->io + REG_QUEUE_ADDRESS, (uint32_t)(queue / PAGE_SIZE));

    struct blockdev *d = &v->dev;
    d->driver = v;
    void *context = v;
    uint16_t config = v->io + REG_CONFIG_VECTOR;
    bool interrupts = false;
    if (pci_find_capability(pci, 0x11) && msi_enable(pci, 1, vblk_interrupt, &context) == 1) {
        config += 4;                                        /* the two vector registers are there now */
        outw(v->io + REG_CONFIG_VECTOR, NO_VECTOR);
        outw(v->io + REG_QUEUE_VECTOR, 0);
        interrupts = inw(v->io + REG_QUEUE_VECTOR) == 0;    /* it reads NO_VECTOR if it could not */
    }
    d->no_interrupt = !interrupts;
    if (!interrupts) v->avail[0] = AVAIL_NO_INTERRUPT;
    outb(v->io + REG_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_DRIVER_OK);

    uint32_t sector = SECTOR_SIZE;
    uint64_t capacity = inl(config + CONFIG_CAPACITY) | ((uint64_t)inl(config + CONFIG_CAPACITY + 4) << 32);
    if (wanted & FEATURE_BLOCK_SIZE) sector = inl(config + CONFIG_BLOCK_SIZE);
    blockdev_set_model(d, "virtio-blk", 10);
    /* The capacity is in units of 512 bytes, whatever the sectors are. */
    if (!blockdev_set_size(d, sector >= SECTOR_SIZE ? capacity / (sector / SECTOR_SIZE) : 0, sector)) {
        outb(v->io + REG_STATUS, 0);                        /* it touches no memory any more */
        dma_free(v->guard, queue, pages);
        dma_free(v->guard, slots, slot_pages);
        return false;
    }
    int index = (int)(v - disks);
    memcpy(d->name, "vd", 2);
    d->name[2] = (char)('a' + index);
    d->name[3] = '\0';
    d->max_sectors = BLK_MAX_SECTORS;
    d->depth = depth;
    d->ops = &vblk_ops;
    d->guard = v->guard;
    d->read_only = features & FEATURE_RO;
    kprintf("virtio-blk: %s, %lu MiB%s\n", d->name, d->sectors / 2048,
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
        if (!setup(v, &pci)) {
            memset(v, 0, sizeof(*v));
            continue;
        }
        disk_count++;
        blockdev_add(&v->dev);
        guard_on_cut(v->guard, vblk_lost, v);
    }
    return disk_count;
}
