#include "nvme.h"
#include "blockdev.h"
#include "cpu.h"
#include "driver.h"
#include "dma.h"
#include "lock.h"
#include "memory.h"
#include "print.h"
#include "storage.h"
#include "string.h"
#include "thread.h"
#include "timer.h"
#include "vmm.h"
#include "inos/errno.h"

/* An NVMe controller takes commands through queues in memory: the driver
   writes 64-byte commands into a submission queue and rings its
   "doorbell" (a register) with the new tail; the controller writes a
   16-byte completion into the paired completion queue. A completion is
   new when its phase bit matches the phase the driver expects; the
   expected phase flips each time the queue wraps around.

   Queue 0 is the admin queue (identify, create queues), used one command
   at a time at start-up, and polled. After it comes an I/O queue for each
   CPU (item 82), as many as the controller has: a CPU sends to its own, so
   CPUs do not wait for each other, and its completions interrupt that same
   CPU (MSI-X). Data is described by PRPs: the physical address of the
   first page (any dword-aligned offset), then of the second page, or of a
   list of the rest. */

#define REG_CAP   0x00                  /* 64-bit: capabilities */
#define REG_CC    0x14                  /* controller configuration */
#define REG_CSTS  0x1C                  /* controller status */
#define REG_AQA   0x24                  /* admin queue sizes */
#define REG_ASQ   0x28                  /* admin submission queue, 64-bit */
#define REG_ACQ   0x30                  /* admin completion queue, 64-bit */
#define DOORBELLS 0x1000                /* two per queue: submission, completion */

#define CC_EN      1u
#define CC_IOSQES  (6u << 16)           /* 64-byte submission entries */
#define CC_IOCQES  (4u << 20)           /* 16-byte completion entries */
#define CSTS_RDY   1u
#define CSTS_CFS   2u                   /* fatal error */

#define ADMIN_CREATE_SQ 0x01
#define ADMIN_CREATE_CQ 0x05
#define ADMIN_IDENTIFY  0x06
#define ADMIN_SET_FEATURES 0x09
#define FEATURE_QUEUES  0x07            /* how many I/O queues we would like */
#define IO_FLUSH        0x00
#define IO_WRITE        0x01
#define IO_READ         0x02

#define QUEUE_ENTRIES 64                /* every queue; 4 KiB of commands */
#define MAX_REQUESTS  (QUEUE_ENTRIES - 1)   /* at once: they fit in any one queue */
#define MAX_QUEUES    16
#define PRP_BYTES     256               /* a request's PRP list: 32 pages */
#define MAX_DISKS     4
#define TIMEOUT_TICKS 500

struct __attribute__((packed)) command {
    uint8_t opcode, flags;
    uint16_t id;
    uint32_t nsid;
    uint64_t reserved;
    uint64_t metadata;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
_Static_assert(sizeof(struct command) == 64, "NVMe commands are 64 bytes");

struct __attribute__((packed)) completion {
    uint32_t result, reserved;
    uint16_t sq_head, sq_id;
    uint16_t id;
    uint16_t status;                    /* bit 0: phase; the rest: 0 if it worked */
};
_Static_assert(sizeof(struct completion) == 16, "NVMe completions are 16 bytes");

struct queue {
    struct command *sq;
    volatile struct completion *cq;
    uint64_t sq_phys, cq_phys;
    uint16_t tail, head;
    uint16_t phase;
    volatile uint32_t *sq_doorbell, *cq_doorbell;
    struct lock lock;                   /* I/O queues: guards the fields above */
    struct nvme_disk *disk;
};

_Static_assert((BLK_MAX_PIECES - 1) * sizeof(uint64_t) <= PRP_BYTES, "a PRP list fits in its place");

struct nvme_disk {
    struct blockdev dev;
    volatile uint8_t *regs;
    struct device_guard *guard;
    struct queue admin, io[MAX_QUEUES];
    int queues;                         /* I/O queues in use */
    uint8_t *prp_lists;                 /* PRP_BYTES per request */
    uint64_t prp_lists_phys;
    uint64_t scratch_phys;              /* a page for identify answers */
    uint32_t sector_shift;              /* 512-byte sectors to its own: >> this */
    uint16_t next_id;                   /* admin commands */
    struct blk_request *sent[MAX_REQUESTS];     /* by command id, which is the slot */
    bool dead;
};

static struct nvme_disk disks[MAX_DISKS];
static int disk_count;

static uint32_t rd32(struct nvme_disk *n, uint32_t reg) { return *(volatile uint32_t *)(n->regs + reg); }
static uint64_t rd64(struct nvme_disk *n, uint32_t reg) {
    return rd32(n, reg) | (uint64_t)rd32(n, reg + 4) << 32;
}
static void wr32(struct nvme_disk *n, uint32_t reg, uint32_t v) { *(volatile uint32_t *)(n->regs + reg) = v; }
static void wr64(struct nvme_disk *n, uint32_t reg, uint64_t v) {
    wr32(n, reg, (uint32_t)v);
    wr32(n, reg + 4, (uint32_t)(v >> 32));
}

static bool wait_ready(struct nvme_disk *n, bool ready, uint64_t ticks) {
    uint64_t start = timer_ticks();
    while (((rd32(n, REG_CSTS) & CSTS_RDY) != 0) != ready) {
        if (timer_ticks() - start > ticks) return false;
        thread_yield();
    }
    return true;
}

/* Put a command in queue q, ring the doorbell, and wait for its completion. */
static bool submit(struct nvme_disk *n, struct queue *q, struct command *c, uint32_t *result) {
    c->id = n->next_id++;
    q->sq[q->tail] = *c;
    q->tail = (uint16_t)((q->tail + 1) % QUEUE_ENTRIES);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *q->sq_doorbell = q->tail;
    uint64_t start = timer_ticks();
    volatile struct completion *done = &q->cq[q->head];
    for (uint32_t spins = 0; (done->status & 1) != q->phase; spins++) {
        if (timer_ticks() - start > TIMEOUT_TICKS || (rd32(n, REG_CSTS) & CSTS_CFS)) {
            kprintf_error("NVMe: %s: a command did not finish\n", n->dev.name);
            return false;
        }
        if (spins < 1000) __asm__ volatile ("pause");
        else thread_yield();
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint16_t status = done->status >> 1;
    bool ours = done->id == c->id;
    if (result) *result = done->result;
    q->head = (uint16_t)((q->head + 1) % QUEUE_ENTRIES);
    if (q->head == 0) q->phase ^= 1;
    *q->cq_doorbell = q->head;
    if (!ours) guard_strike(n->guard, "answered a command that nobody gave");
    return ours && status == 0;
}

/* Describe a request's pieces with PRPs. */
static void set_prps(struct nvme_disk *n, struct command *c, const struct blk_request *r) {
    c->prp1 = r->piece[0].phys;
    if (r->pieces == 2) {
        c->prp2 = r->piece[1].phys;
    } else if (r->pieces > 2) {
        uint64_t *list = (uint64_t *)(n->prp_lists + (size_t)r->slot * PRP_BYTES);
        for (int i = 1; i < r->pieces; i++) list[i - 1] = r->piece[i].phys;
        c->prp2 = n->prp_lists_phys + (uint64_t)r->slot * PRP_BYTES;
    }
}

static void nvme_submit(struct blockdev *d, struct blk_request *r) {
    struct nvme_disk *n = d->driver;
    struct command c;
    memset(&c, 0, sizeof(c));
    c.opcode = r->op == BLK_READ ? IO_READ : r->op == BLK_WRITE ? IO_WRITE : IO_FLUSH;
    c.id = (uint16_t)r->slot;
    c.nsid = 1;
    if (r->op != BLK_FLUSH) {
        uint64_t lba = r->lba >> n->sector_shift;
        c.cdw10 = (uint32_t)lba;
        c.cdw11 = (uint32_t)(lba >> 32);
        c.cdw12 = (r->count >> n->sector_shift) - 1;    /* counts from 0 */
        set_prps(n, &c, r);
    }
    /* This CPU's queue. (If the thread moves to another CPU just now, that
       is only slower: the queue has its lock.) */
    struct queue *q = &n->io[cpu_current()->index % n->queues];
    lock_acquire(&q->lock);
    if (__atomic_load_n(&n->dead, __ATOMIC_ACQUIRE)) {
        lock_release(&q->lock);
        blockdev_complete(r, false);
        return;
    }
    __atomic_store_n(&n->sent[r->slot], r, __ATOMIC_RELEASE);
    q->sq[q->tail] = c;
    q->tail = (uint16_t)((q->tail + 1) % QUEUE_ENTRIES);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *q->sq_doorbell = q->tail;
    lock_release(&q->lock);
}

/* Complete what is new in one completion queue. */
static void reap(struct queue *q) {
    struct nvme_disk *n = q->disk;
    struct blk_request *done = NULL;
    lock_acquire(&q->lock);
    bool any = false;
    /* Once round at most: a controller that goes on writing would keep us here. */
    for (int seen = 0; seen < QUEUE_ENTRIES && (q->cq[q->head].status & 1) == q->phase; seen++) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint16_t id = q->cq[q->head].id, status = q->cq[q->head].status >> 1;
        q->head = (uint16_t)((q->head + 1) % QUEUE_ENTRIES);
        if (q->head == 0) q->phase ^= 1;
        any = true;
        struct blk_request *r = id < MAX_REQUESTS ? __atomic_exchange_n(&n->sent[id], NULL, __ATOMIC_ACQ_REL) : NULL;
        if (r == NULL) {
            guard_strike(n->guard, "finished a request that nobody made");
            continue;
        }
        r->ok = status == 0;
        r->next = done;
        done = r;
    }
    if (any) *q->cq_doorbell = q->head;
    lock_release(&q->lock);
    while (done) {
        struct blk_request *r = done;
        done = r->next;
        blockdev_complete(r, r->ok);
    }
}

static void nvme_interrupt(void *queue) {
    reap(queue);
}

static void nvme_poll(struct blockdev *d) {
    struct nvme_disk *n = d->driver;
    for (int i = 0; i < n->queues; i++) reap(&n->io[i]);
}

static void nvme_give_up(struct blockdev *d) {
    struct nvme_disk *n = d->driver;
    bool first = !__atomic_exchange_n(&n->dead, true, __ATOMIC_ACQ_REL);
    d->read_only = true;
    if (first) {
        kprintf_error("NVMe: %s does not answer: giving up on it\n", d->name);
        wr32(n, REG_CC, rd32(n, REG_CC) & ~CC_EN);      /* a stopped controller touches no memory */
        wait_ready(n, false, TIMEOUT_TICKS);
    }
    /* Whoever was sending has seen `dead`, or is in `sent`. */
    for (int i = 0; i < n->queues; i++) {
        lock_acquire(&n->io[i].lock);
        lock_release(&n->io[i].lock);
    }
    for (int i = 0; i < MAX_REQUESTS; i++) {
        struct blk_request *r = __atomic_exchange_n(&n->sent[i], NULL, __ATOMIC_ACQ_REL);
        if (r) blockdev_complete(r, false);
    }
}

static const struct blockdev_ops nvme_ops = {
    .submit = nvme_submit,
    .poll = nvme_poll,
    .give_up = nvme_give_up,
};

static bool make_queue(struct nvme_disk *n, struct queue *q, int number, uint32_t stride) {
    q->sq = dma_alloc(n->guard, 1, PAGE_SIZE, &q->sq_phys);
    q->cq = dma_alloc(n->guard, 1, PAGE_SIZE, &q->cq_phys);
    if (!q->sq || !q->cq) return false;
    q->tail = q->head = 0;
    q->phase = 1;                                   /* the first pass writes phase 1 */
    q->sq_doorbell = (volatile uint32_t *)(n->regs + DOORBELLS + (2 * number) * stride);
    q->cq_doorbell = (volatile uint32_t *)(n->regs + DOORBELLS + (2 * number + 1) * stride);
    return true;
}

static bool identify(struct nvme_disk *n, uint32_t cns, uint32_t nsid) {
    struct command c;
    memset(&c, 0, sizeof(c));
    c.opcode = ADMIN_IDENTIFY;
    c.nsid = nsid;
    c.prp1 = n->scratch_phys;
    c.cdw10 = cns;
    return submit(n, &n->admin, &c, NULL);
}

static bool setup(struct nvme_disk *n, struct device *device) {
    n->guard = device->guard;
    n->regs = device_map_bar(device, 0, 0, DOORBELLS);
    if (n->regs == NULL) return false;
    device_enable(device);
    uint64_t cap = rd64(n, REG_CAP);
    uint32_t stride = 4u << ((cap >> 32) & 0xF);
    int wanted = cpu_count < MAX_QUEUES ? cpu_count : MAX_QUEUES;
    /* The controller says how far apart the doorbells are: up to 128 KiB. */
    if (device_map_bar(device, 0, DOORBELLS, (uint64_t)(2 * wanted + 2) * stride) == NULL) return false;
    if ((cap & 0xFFFF) + 1 < QUEUE_ENTRIES) return false;   /* its queues are smaller than ours */
    uint64_t timeout = ((cap >> 24) & 0xFF) * 50 + 100;     /* CAP.TO is in 500 ms units; ticks are 10 ms */
    if (((cap >> 48) & 0xF) != 0) return false;            /* the smallest page it takes is not 4 KiB */

    wr32(n, REG_CC, 0);                                     /* reset */
    if (!wait_ready(n, false, timeout)) return false;
    uint8_t *answer = dma_alloc(n->guard, 1, PAGE_SIZE, &n->scratch_phys);
    uint64_t list_pages = align_up(MAX_REQUESTS * PRP_BYTES) / PAGE_SIZE;
    n->prp_lists = dma_alloc(n->guard, list_pages, PAGE_SIZE, &n->prp_lists_phys);
    if (!answer || !n->prp_lists || !make_queue(n, &n->admin, 0, stride)) return false;
    wr32(n, REG_AQA, (QUEUE_ENTRIES - 1) << 16 | (QUEUE_ENTRIES - 1));
    wr64(n, REG_ASQ, n->admin.sq_phys);
    wr64(n, REG_ACQ, n->admin.cq_phys);
    wr32(n, REG_CC, CC_EN | CC_IOSQES | CC_IOCQES);
    if (!wait_ready(n, true, timeout)) return false;

    /* The controller: its model, bytes 24-63, and the most it moves at once
       (byte 77: a power of two of its smallest page, 4 KiB; 0: no limit). */
    if (!identify(n, 1, 0)) return false;
    struct blockdev *d = &n->dev;
    blockdev_set_model(d, answer + 24, 40);
    d->max_sectors = BLK_MAX_SECTORS;
    if (answer[77] > 0 && answer[77] < 5) d->max_sectors = 8u << answer[77];

    /* Namespace 1: its size, and its sector size (512 to 4096: item 88). */
    if (!identify(n, 0, 1)) return false;
    uint64_t sectors;
    memcpy(&sectors, answer, 8);
    uint8_t format = answer[26] & 0xF;
    uint32_t lbaf;
    memcpy(&lbaf, answer + 128 + 4 * format, 4);
    uint32_t size_bits = (lbaf >> 16) & 0xFF;
    if (size_bits < 9 || size_bits > 12 || (lbaf & 0xFFFF) != 0) {
        kprintf("NVMe: namespace 1 has sectors of a kind we do not know: not used\n");
        return false;
    }
    n->sector_shift = size_bits - 9;
    if (!blockdev_set_size(d, sectors, 1u << size_bits)) return false;

    /* The I/O queues, one per CPU: ask how many we may have (the answer
       counts from 0, submission queues low, completion queues high). */
    struct command c;
    uint32_t granted = 0;
    memset(&c, 0, sizeof(c));
    c.opcode = ADMIN_SET_FEATURES;
    c.cdw10 = FEATURE_QUEUES;
    c.cdw11 = (uint32_t)(wanted - 1) << 16 | (uint32_t)(wanted - 1);
    if (!submit(n, &n->admin, &c, &granted)) granted = 0;
    int most = (int)((granted & 0xFFFF) < (granted >> 16) ? granted & 0xFFFF : granted >> 16) + 1;
    if (wanted > most) wanted = most;
    /* MSI-X table entry q interrupts CPU q, for queue q + 1. (Entry 0 is the
       admin queue's too; it stays quiet once this is over.) */
    void *contexts[MAX_QUEUES];
    for (int q = 0; q < wanted; q++) {
        contexts[q] = &n->io[q];
        n->io[q].disk = n;
        if (!make_queue(n, &n->io[q], q + 1, stride)) return false;
    }
    int vectors = device_interrupts(device, wanted, nvme_interrupt, contexts);
    if (vectors > 0 && vectors < wanted) wanted = vectors;
    for (int q = 0; q < wanted; q++) {
        /* The completion queue first, then its submission queue. */
        memset(&c, 0, sizeof(c));
        c.opcode = ADMIN_CREATE_CQ;
        c.prp1 = n->io[q].cq_phys;
        c.cdw10 = (QUEUE_ENTRIES - 1) << 16 | (uint32_t)(q + 1);
        c.cdw11 = (uint32_t)q << 16 | (vectors ? 2 : 0) | 1;    /* its vector, interrupts on; contiguous */
        if (!submit(n, &n->admin, &c, NULL)) return false;
        memset(&c, 0, sizeof(c));
        c.opcode = ADMIN_CREATE_SQ;
        c.prp1 = n->io[q].sq_phys;
        c.cdw10 = (QUEUE_ENTRIES - 1) << 16 | (uint32_t)(q + 1);
        c.cdw11 = (uint32_t)(q + 1) << 16 | 1;                  /* completes on CQ q + 1; contiguous */
        if (!submit(n, &n->admin, &c, NULL)) return false;
    }
    n->queues = wanted;
    d->no_interrupt = vectors == 0;

    int index = (int)(n - disks);
    memcpy(d->name, "nvme", 4);
    d->name[4] = (char)('0' + index);
    d->name[5] = '\0';
    d->depth = MAX_REQUESTS;
    d->ops = &nvme_ops;
    d->guard = n->guard;
    d->driver = n;
    kprintf("NVMe: %s: %s, %lu MiB, %u-byte sectors, %d queue%s\n", d->name, d->model, d->sectors / 2048,
            d->sector_size, n->queues, n->queues == 1 ? "" : "s");
    return true;
}

static void nvme_lost(struct device *device) {
    storage_disk_lost(&((struct nvme_disk *)device->data)->dev);
}

static int probe(struct device *device) {
    if (disk_count == MAX_DISKS) return -ENOSPC;
    struct nvme_disk *n = &disks[disk_count];
    memset(n, 0, sizeof(*n));
    device->data = n;
    if (!setup(n, device)) {
        device_interrupts_off(device);
        /* After a reset it knows none of our memory. */
        if (n->regs) wr32(n, REG_CC, 0);
        if (n->regs == NULL || wait_ready(n, false, 100)) device_quiet(device);
        return -EIO;
    }
    disk_count++;
    blockdev_add(&n->dev);
    return 0;
}

static const struct driver_match matches[] = { MATCH_CLASS(0x01, 0x08, 0x02), { 0 } };   /* storage, NVM, NVMe */

const struct driver nvme_driver = {
    .name = "nvme", .class = DRIVER_DISK, .needs = DRIVER_REGISTERS | DRIVER_DMA | DRIVER_INTERRUPTS,
    .matches = matches, .probe = probe, .lost = nvme_lost,
};
