#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "driver.h"

/* Virtio devices as version 1 of the standard has them ("modern"): registers in
   memory BARs, that capabilities in the configuration space point at, and queues
   whose three parts can be anywhere. For any such driver; virtio_gpu.c is the
   first. (virtio_blk.c talks to the older kind, through I/O ports.) */

#define VIRTIO_VENDOR_ID 0x1AF4

#define VIRTIO_VERSION_1       (1ull << 32)     /* always asked for: without it this file cannot drive it */
#define VIRTIO_ACCESS_PLATFORM (1ull << 33)     /* its addresses go through the IOMMU; taken if offered */

struct virtio {
    struct device *device;
    volatile uint8_t *common;           /* the registers that all of them have */
    volatile uint8_t *notify;           /* where a queue's number is written to say "look there" */
    volatile uint8_t *config;           /* this kind's own registers, NULL if it has none */
    uint32_t notify_bytes, notify_step, config_bytes;
};

/* Descriptors that point at pieces of memory, a ring in which the driver offers
   chains of them, and one in which the device gives them back. */
struct virtio_desc {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
};
#define VIRTIO_DESC_NEXT  1
#define VIRTIO_DESC_WRITE 2             /* the device writes this piece */

struct virtio_queue {
    uint16_t size;                      /* a power of two */
    uint64_t phys;                      /* of all three, in memory from dma_alloc */
    struct virtio_desc *desc;
    volatile uint16_t *avail;           /* flags, index, ring[size] */
    volatile uint16_t *used;            /* flags, index, then {u32 id, u32 length}[] */
    volatile uint16_t *notify;
    uint16_t number;
    uint16_t offered;                   /* chains, since virtio_queue_start; it wraps */
};

/* Find and map the registers. False if this is no device of the modern kind, or it
   says impossible things. */
bool virtio_map(struct virtio *v, struct device *device);

/* Reset it. When this gives true it knows no address any more, sends no
   interrupts, and does nothing. Never sleeps; also for the CPU that panics. */
bool virtio_reset(struct virtio *v);

/* Reset it and agree on features: *features is what we would like, then what we
   got. False if it does not want that. Then start the queues, and call virtio_ready. */
bool virtio_begin(struct virtio *v, uint64_t *features);

/* Memory for queue `number`, at most `most` entries. Once: virtio_queue_start can use it
   again after each reset. False: there is no such queue, or no memory. */
bool virtio_queue_make(struct virtio *v, struct virtio_queue *q, uint16_t number, uint16_t most);

/* Empty it and give it to the device. `vector`: which of the device's interrupts
   says that the used ring moved, or -1. *interrupts: does it have that one? */
bool virtio_queue_start(struct virtio *v, struct virtio_queue *q, int vector, bool *interrupts);
void virtio_ready(struct virtio *v);

/* Offer the chain that starts at descriptor `first`; the device looks after virtio_kick. */
void virtio_offer(struct virtio_queue *q, uint16_t first);
void virtio_kick(struct virtio_queue *q);

/* How many of the chains offered it has not given back. More than were offered, so
   more than `size`: nonsense. */
uint16_t virtio_waiting(const struct virtio_queue *q);
