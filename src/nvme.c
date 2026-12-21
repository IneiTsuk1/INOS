#include "nvme.h"
#include "blockdev.h"
#include "memory.h"
#include "mutex.h"
#include "pci.h"
#include "pmm.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "timer.h"
#include "vmm.h"

/* An NVMe controller takes commands through queues in memory: the driver
   writes 64-byte commands into a submission queue and rings its
   "doorbell" (a register) with the new tail; the controller writes a
   16-byte completion into the paired completion queue. A completion is
   new when its phase bit matches the phase the driver expects; the
   expected phase flips each time the queue wraps around.

   Queue 0 is the admin queue (identify, create queues); queue 1 is the
   one I/O queue this driver makes. Data is described by PRPs: the
   physical address of the first page (any dword-aligned offset), then
   of the second page, or of a list of the rest. One command at a time per
   controller, polled. */

#define REG_CAP   0x00                  /* 64-bit: capabilities */
#define REG_CC    0x14                  /* controller configuration */
#define REG_CSTS  0x1C                  /* controller status */
#define REG_AQA   0x24                  /* admin queue sizes */
#define REG_ASQ   0x28                  /* admin submission queue, 64-bit */
#define REG_ACQ   0x30                  /* admin completion queue, 64-bit */

#define CC_EN      1u
#define CC_IOSQES  (6u << 16)           /* 64-byte submission entries */
#define CC_IOCQES  (4u << 20)           /* 16-byte completion entries */
#define CSTS_RDY   1u
#define CSTS_CFS   2u                   /* fatal error */

#define ADMIN_CREATE_SQ 0x01
#define ADMIN_CREATE_CQ 0x05
#define ADMIN_IDENTIFY  0x06
#define IO_FLUSH        0x00
#define IO_WRITE        0x01
#define IO_READ         0x02

#define QUEUE_ENTRIES 64                /* both queues; 4 KiB of commands */
#define MAX_SECTORS   256               /* 128 KiB: 32 pages, PRP list fits easily */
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
};

struct nvme_disk {
    struct blockdev dev;
    volatile uint8_t *regs;
    struct queue admin, io;
    uint64_t *prp_list;                 /* one page */
    uint64_t prp_list_phys;
    uint8_t *bounce;                    /* for buffers that are not dword aligned */
    uint64_t scratch_phys;              /* a page for identify answers */
    uint16_t next_id;
    struct mutex lock;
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
    if (result) *result = done->result;
    q->head = (uint16_t)((q->head + 1) % QUEUE_ENTRIES);
    if (q->head == 0) q->phase ^= 1;
    *q->cq_doorbell = q->head;
    return status == 0;
}

/* Describe `bytes` at `buffer` with PRPs. False if it cannot be. */
static bool set_prps(struct nvme_disk *n, struct command *c, void *buffer, uint32_t bytes) {
    uint64_t virt = (uint64_t)buffer;
    if (virt & 3) return false;
    uint64_t first = vmm_translate(virt);
    if (first == 0) return false;
    c->prp1 = first;
    uint32_t in_first = PAGE_SIZE - (uint32_t)(virt & (PAGE_SIZE - 1));
    if (bytes <= in_first) return true;
    uint64_t next = virt + in_first;
    uint32_t left = bytes - in_first;
    uint32_t pages = (left + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages == 1) {
        c->prp2 = vmm_translate(next);
        return c->prp2 != 0;
    }
    if (pages > PAGE_SIZE / 8) return false;
    for (uint32_t i = 0; i < pages; i++) {
        n->prp_list[i] = vmm_translate(next + (uint64_t)i * PAGE_SIZE);
        if (n->prp_list[i] == 0) return false;
    }
    c->prp2 = n->prp_list_phys;
    return true;
}

static bool io(struct blockdev *d, uint8_t opcode, uint64_t lba, uint32_t count, void *buffer) {
    struct nvme_disk *n = d->driver;
    uint32_t bytes = count * SECTOR_SIZE;
    mutex_lock(&n->lock);
    bool bounce = ((uint64_t)buffer & 3) != 0;
    if (bounce && opcode == IO_WRITE) memcpy(n->bounce, buffer, bytes);
    struct command c;
    memset(&c, 0, sizeof(c));
    c.opcode = opcode;
    c.nsid = 1;
    c.cdw10 = (uint32_t)lba;
    c.cdw11 = (uint32_t)(lba >> 32);
    c.cdw12 = count - 1;                            /* counts from 0 */
    bool ok = set_prps(n, &c, bounce ? n->bounce : buffer, bytes) && submit(n, &n->io, &c, NULL);
    if (ok && bounce && opcode == IO_READ) memcpy(buffer, n->bounce, bytes);
    mutex_unlock(&n->lock);
    return ok;
}

static bool nvme_read(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer) {
    return io(d, IO_READ, lba, count, buffer);
}

static bool nvme_write(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer) {
    return io(d, IO_WRITE, lba, count, (void *)buffer);
}

static bool nvme_flush(struct blockdev *d) {
    struct nvme_disk *n = d->driver;
    mutex_lock(&n->lock);
    struct command c;
    memset(&c, 0, sizeof(c));
    c.opcode = IO_FLUSH;
    c.nsid = 1;
    bool ok = submit(n, &n->io, &c, NULL);
    mutex_unlock(&n->lock);
    return ok;
}

static const struct blockdev_ops nvme_ops = {
    .read = nvme_read,
    .write = nvme_write,
    .flush = nvme_flush,
    .reset = NULL,
};

static bool make_queue(struct nvme_disk *n, struct queue *q, int number, uint32_t stride) {
    q->sq_phys = pmm_alloc_page();
    q->cq_phys = pmm_alloc_page();
    if (!q->sq_phys || !q->cq_phys) return false;
    memset(phys_to_virt(q->sq_phys), 0, PAGE_SIZE);
    memset(phys_to_virt(q->cq_phys), 0, PAGE_SIZE);
    q->sq = phys_to_virt(q->sq_phys);
    q->cq = phys_to_virt(q->cq_phys);
    q->tail = q->head = 0;
    q->phase = 1;                                   /* the first pass writes phase 1 */
    q->sq_doorbell = (volatile uint32_t *)(n->regs + 0x1000 + (2 * number) * stride);
    q->cq_doorbell = (volatile uint32_t *)(n->regs + 0x1000 + (2 * number + 1) * stride);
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

static bool setup(struct nvme_disk *n, const struct pci_device *pci) {
    uint64_t bar = pci_bar_address(pci, 0);
    if (bar == 0) return false;
    pci_enable(pci);
    n->regs = pci_map_mmio(bar, 0x2000);
    if (n->regs == NULL) return false;
    uint64_t cap = rd64(n, REG_CAP);
    uint32_t stride = 4u << ((cap >> 32) & 0xF);
    uint64_t timeout = ((cap >> 24) & 0xFF) * 50 + 100;     /* CAP.TO is in 500 ms units; ticks are 10 ms */
    if (((cap >> 48) & 0xF) != 0) return false;            /* the smallest page it takes is not 4 KiB */

    wr32(n, REG_CC, 0);                                     /* reset */
    if (!wait_ready(n, false, timeout)) return false;
    n->scratch_phys = pmm_alloc_page();
    uint64_t list = pmm_alloc_page();
    uint64_t bounce = pmm_alloc_contiguous(MAX_SECTORS * SECTOR_SIZE / PAGE_SIZE, PAGE_SIZE);
    if (!n->scratch_phys || !list || !bounce ||
        !make_queue(n, &n->admin, 0, stride) || !make_queue(n, &n->io, 1, stride)) return false;
    n->prp_list = phys_to_virt(list);
    n->prp_list_phys = list;
    n->bounce = phys_to_virt(bounce);
    wr32(n, REG_AQA, (QUEUE_ENTRIES - 1) << 16 | (QUEUE_ENTRIES - 1));
    wr64(n, REG_ASQ, n->admin.sq_phys);
    wr64(n, REG_ACQ, n->admin.cq_phys);
    wr32(n, REG_CC, CC_EN | CC_IOSQES | CC_IOCQES);
    if (!wait_ready(n, true, timeout)) return false;

    /* The controller: its model, bytes 24-63. */
    uint8_t *answer = phys_to_virt(n->scratch_phys);
    if (!identify(n, 1, 0)) return false;
    struct blockdev *d = &n->dev;
    memcpy(d->model, answer + 24, 40);
    d->model[40] = '\0';
    for (int i = 39; i >= 0 && d->model[i] == ' '; i--) d->model[i] = '\0';

    /* Namespace 1: its size, and its sector size (we need 512). */
    if (!identify(n, 0, 1)) return false;
    uint64_t sectors;
    memcpy(&sectors, answer, 8);
    uint8_t format = answer[26] & 0xF;
    uint32_t lbaf;
    memcpy(&lbaf, answer + 128 + 4 * format, 4);
    if (((lbaf >> 16) & 0xFF) != 9) {
        kprintf("NVMe: namespace 1 does not use 512-byte sectors: not used\n");
        return false;
    }

    /* The I/O queues: the completion queue first, then its submission queue. */
    struct command c;
    memset(&c, 0, sizeof(c));
    c.opcode = ADMIN_CREATE_CQ;
    c.prp1 = n->io.cq_phys;
    c.cdw10 = (QUEUE_ENTRIES - 1) << 16 | 1;
    c.cdw11 = 1;                                    /* physically contiguous, no interrupts */
    if (!submit(n, &n->admin, &c, NULL)) return false;
    memset(&c, 0, sizeof(c));
    c.opcode = ADMIN_CREATE_SQ;
    c.prp1 = n->io.sq_phys;
    c.cdw10 = (QUEUE_ENTRIES - 1) << 16 | 1;
    c.cdw11 = 1u << 16 | 1;                         /* completes on CQ 1; contiguous */
    if (!submit(n, &n->admin, &c, NULL)) return false;

    int index = (int)(n - disks);
    memcpy(d->name, "nvme", 4);
    d->name[4] = (char)('0' + index);
    d->name[5] = '\0';
    d->sectors = sectors;
    d->max_sectors = MAX_SECTORS;
    d->ops = &nvme_ops;
    d->driver = n;
    kprintf("NVMe: %s: %s, %lu MiB\n", d->name, d->model, sectors / 2048);
    return true;
}

int nvme_init(void) {
    struct pci_device pci;
    for (int c = 0; disk_count < MAX_DISKS && pci_find_nth(0x01, 0x08, 0x02, c, &pci); c++) {
        struct nvme_disk *n = &disks[disk_count];
        memset(n, 0, sizeof(*n));
        if (!setup(n, &pci)) {
            kprintf("NVMe: the controller at %u:%u.%u could not be set up\n",
                    pci.bus, pci.device, pci.function);
            continue;
        }
        disk_count++;
        blockdev_add(&n->dev);
    }
    return disk_count;
}
