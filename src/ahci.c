#include "ahci.h"
#include "blockdev.h"
#include "driver.h"
#include "dma.h"
#include "lock.h"
#include "memory.h"
#include "mutex.h"
#include "print.h"
#include "storage.h"
#include "string.h"
#include "thread.h"
#include "timer.h"
#include "vmm.h"
#include "inos/errno.h"

/* An AHCI controller has up to 32 ports, one disk each. Its registers are
   memory (BAR 5): a global part, then 128 bytes per port. To run a
   command on a port, the driver fills in:
   - a command header (in the port's command list): where the command
     table is, how many PRD entries it has, and whether it writes;
   - the command table: the ATA command itself as a 20-byte "FIS", then
     the PRD table, one entry per piece of physically contiguous memory;
   and sets the slot's bit in the port's Command Issue register. The
   controller clears the bit when the command is done, and interrupts.

   There are up to 32 slots. A disk with native command queuing (NCQ,
   item 82) works on many at once, in the order it likes best; each such
   command also has a bit in the SATA Active register, which the disk
   clears when that one is done. A disk without it gets several commands
   too, but does them one after the other. */

/* Global registers. */
#define HBA_CAP  0x00
#define HBA_GHC  0x04
#define HBA_PI   0x0C                   /* ports implemented, one bit each */
#define HBA_IS   0x08                   /* which ports interrupt, one bit each */
#define GHC_AE   (1u << 31)             /* AHCI mode (not the old IDE one) */
#define GHC_IE   (1u << 1)              /* interrupts on */
#define CAP_NCQ  (1u << 30)
#define CAP_SLOTS(cap) ((int)(((cap) >> 8) & 31) + 1)

/* Port registers, at 0x100 + port * 0x80. */
#define PORT_CLB   0x00                 /* command list address    */
#define PORT_CLBU  0x04
#define PORT_FB    0x08                 /* received-FIS area       */
#define PORT_FBU   0x0C
#define PORT_IS    0x10                 /* interrupt status        */
#define PORT_IE    0x14                 /* which of those interrupt */
#define PORT_CMD   0x18
#define PORT_TFD   0x20                 /* the disk's status, error */
#define PORT_SIG   0x24
#define PORT_SSTS  0x28
#define PORT_SERR  0x30
#define PORT_SACT  0x34                 /* SATA active: NCQ commands under way */
#define PORT_CI    0x38                 /* command issue           */

#define CMD_ST   (1u << 0)              /* start processing commands */
#define CMD_FRE  (1u << 4)              /* receive FISes             */
#define CMD_FR   (1u << 14)
#define CMD_CR   (1u << 15)
#define IS_TFES  (1u << 30)             /* task file error           */
#define IS_ERRORS 0x7D000010            /* that, bus and interface errors, unknown FIS */
#define IE_WANTED (IS_ERRORS | 0x2F)    /* and every kind of "a FIS came" */
#define TFD_BSY  0x80
#define TFD_DRQ  0x08
#define TFD_ERR  0x01
#define SIG_SATA 0x00000101             /* an ATA disk (not ATAPI) */

#define ATA_READ_DMA_EXT   0x25
#define ATA_WRITE_DMA_EXT  0x35
#define ATA_READ_QUEUED    0x60         /* READ FPDMA QUEUED (NCQ) */
#define ATA_WRITE_QUEUED   0x61
#define ATA_FLUSH_EXT      0xEA
#define ATA_IDENTIFY       0xEC
#define FIS_H2D            0x27

#define MAX_PRDS     BLK_MAX_PIECES
#define MAX_SLOTS    32
#define TABLE_BYTES  1024               /* a command table's place, by slot */
#define MAX_DISKS    8
#define MAX_CONTROLLERS 4
#define TIMEOUT_TICKS 500               /* 5 s */

struct __attribute__((packed)) command_header {
    uint16_t flags;                     /* bits 0-4: FIS length in dwords; bit 6: write */
    uint16_t prdt_length;
    uint32_t bytes_done;
    uint32_t table_low, table_high;
    uint32_t reserved[4];
};

struct __attribute__((packed)) prd {
    uint32_t address_low, address_high;
    uint32_t reserved;
    uint32_t bytes;                     /* byte count - 1; bit 31: interrupt */
};

struct __attribute__((packed)) command_table {
    uint8_t fis[64];
    uint8_t atapi[16];
    uint8_t reserved[48];
    struct prd prdt[MAX_PRDS];
};

struct ahci_disk {
    struct blockdev dev;
    volatile uint8_t *hba, *port;       /* the controller's and the port's registers */
    int port_number;
    struct command_header *list;        /* 32 headers, one per slot */
    uint8_t *tables;                    /* TABLE_BYTES per slot */
    uint64_t tables_phys;
    bool ncq;
    struct lock lock;                   /* guards the port's registers, and what follows */
    struct blk_request *sent[MAX_SLOTS];
    uint32_t running;                   /* bit n: slot n was given to the controller */
    bool stopped;                       /* after an error: nothing goes until ahci_reset */
    struct mutex reset_lock;            /* one reset at a time */
};

_Static_assert(sizeof(struct command_table) <= TABLE_BYTES, "a command table fits in its place");

static struct ahci_disk disks[MAX_DISKS];
static int disk_count;

struct controller {
    volatile uint8_t *hba;
    struct device_guard *guard;
    bool interrupts;
};
static struct controller controllers[MAX_CONTROLLERS];
static int controller_count;

static uint32_t rd(volatile uint8_t *base, uint32_t reg) {
    return *(volatile uint32_t *)(base + reg);
}

static void wr(volatile uint8_t *base, uint32_t reg, uint32_t value) {
    *(volatile uint32_t *)(base + reg) = value;
}

/* Wait until (register & mask) == want. False after a timeout. */
static bool wait_for(volatile uint8_t *base, uint32_t reg, uint32_t mask, uint32_t want) {
    uint64_t start = timer_ticks();
    for (uint32_t spins = 0; (rd(base, reg) & mask) != want; spins++) {
        if (timer_ticks() - start > TIMEOUT_TICKS) return false;
        if (spins < 1000) __asm__ volatile ("pause");
        else thread_yield();
    }
    return true;
}

static bool port_stop(volatile uint8_t *port) {
    wr(port, PORT_CMD, rd(port, PORT_CMD) & ~CMD_ST);
    if (!wait_for(port, PORT_CMD, CMD_CR, 0)) return false;
    wr(port, PORT_CMD, rd(port, PORT_CMD) & ~CMD_FRE);
    return wait_for(port, PORT_CMD, CMD_FR, 0);
}

static void port_start(volatile uint8_t *port) {
    wait_for(port, PORT_CMD, CMD_CR, 0);
    wr(port, PORT_CMD, rd(port, PORT_CMD) | CMD_FRE);
    wr(port, PORT_CMD, rd(port, PORT_CMD) | CMD_ST);
}

/* Write slot `slot`'s command: its table's FIS, and its header. The PRD
   table is filled in already. */
static void set_command(struct ahci_disk *a, int slot, uint8_t command, uint64_t lba, uint32_t count,
                        int prds, bool write) {
    struct command_table *table = (struct command_table *)(a->tables + (size_t)slot * TABLE_BYTES);
    bool queued = command == ATA_READ_QUEUED || command == ATA_WRITE_QUEUED;
    uint8_t *fis = table->fis;
    memset(fis, 0, sizeof(table->fis));
    fis[0] = FIS_H2D;
    fis[1] = 0x80;                                      /* this is a command */
    fis[2] = command;
    fis[4] = (uint8_t)lba;
    fis[5] = (uint8_t)(lba >> 8);
    fis[6] = (uint8_t)(lba >> 16);
    fis[7] = 0x40;                                      /* LBA mode */
    fis[8] = (uint8_t)(lba >> 24);
    fis[9] = (uint8_t)(lba >> 32);
    fis[10] = (uint8_t)(lba >> 40);
    if (queued) {                                       /* the count is where "features" were, */
        fis[3] = (uint8_t)count;
        fis[11] = (uint8_t)(count >> 8);
        fis[12] = (uint8_t)(slot << 3);                 /* and the tag where the count was */
    } else {
        fis[12] = (uint8_t)count;
        fis[13] = (uint8_t)(count >> 8);
    }
    uint64_t phys = a->tables_phys + (uint64_t)slot * TABLE_BYTES;
    struct command_header *h = &a->list[slot];
    h->flags = (uint16_t)(5 | (write ? 1u << 6 : 0));   /* a 5-dword FIS */
    h->prdt_length = (uint16_t)prds;
    h->bytes_done = 0;
    h->table_low = (uint32_t)phys;
    h->table_high = (uint32_t)(phys >> 32);
}

static void set_prd(struct ahci_disk *a, int slot, int n, uint64_t phys, uint32_t bytes) {
    struct command_table *table = (struct command_table *)(a->tables + (size_t)slot * TABLE_BYTES);
    table->prdt[n] = (struct prd){ (uint32_t)phys, (uint32_t)(phys >> 32), 0, bytes - 1 };
}

static void ahci_submit(struct blockdev *d, struct blk_request *r) {
    struct ahci_disk *a = d->driver;
    int slot = r->slot;
    bool write = r->op == BLK_WRITE;
    if (r->op == BLK_FLUSH) {
        set_command(a, slot, ATA_FLUSH_EXT, 0, 0, 0, false);
    } else {
        uint32_t per = d->sector_size / SECTOR_SIZE;
        for (int i = 0; i < r->pieces; i++) set_prd(a, slot, i, r->piece[i].phys, r->piece[i].bytes);
        set_command(a, slot, a->ncq ? (write ? ATA_WRITE_QUEUED : ATA_READ_QUEUED)
                                    : (write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT),
                    r->lba / per, r->count / per, r->pieces, write);
    }
    lock_acquire(&a->lock);
    if (a->stopped) {                                   /* tried again after a reset */
        lock_release(&a->lock);
        blockdev_complete(r, false);
        return;
    }
    a->sent[slot] = r;
    a->running |= 1u << slot;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (a->ncq && r->op != BLK_FLUSH) wr(a->port, PORT_SACT, 1u << slot);
    wr(a->port, PORT_CI, 1u << slot);
    lock_release(&a->lock);
}

static void complete_slots(struct ahci_disk *a, struct blk_request **sent, uint32_t slots, bool ok) {
    (void)a;
    for (int slot = 0; slot < MAX_SLOTS; slot++) {
        if (slots & (1u << slot)) blockdev_complete(sent[slot], ok);
    }
}

/* Complete what the port has finished. After an error the port has stopped,
   and with NCQ the disk has dropped every command it had: all of them
   fail, and are tried again after a reset (blockdev.c). */
static void ahci_poll(struct blockdev *d) {
    struct ahci_disk *a = d->driver;
    struct blk_request *sent[MAX_SLOTS];
    lock_acquire(&a->lock);
    uint32_t status = rd(a->port, PORT_IS);
    wr(a->port, PORT_IS, status);
    uint32_t done = a->running & ~(rd(a->port, PORT_CI) | rd(a->port, PORT_SACT));
    uint32_t failed = 0;
    if ((status & IS_ERRORS) && a->running) {
        a->stopped = true;
        failed = a->running;                            /* also `done`: which one it was, we cannot tell */
        done = 0;
    }
    memcpy(sent, a->sent, sizeof(sent));
    a->running &= ~(done | failed);
    lock_release(&a->lock);
    if (failed) {
        /* Let nothing go on writing to memory we are about to give back. */
        wr(a->port, PORT_CMD, rd(a->port, PORT_CMD) & ~CMD_ST);
        for (int i = 0; i < 100000 && (rd(a->port, PORT_CMD) & CMD_CR); i++) __asm__ volatile ("pause");
    }
    complete_slots(a, sent, done, true);
    complete_slots(a, sent, failed, false);
}

/* One interrupt for the whole controller: look at each port it names. */
static void ahci_interrupt(void *context) {
    struct controller *c = context;
    uint32_t ports = rd(c->hba, HBA_IS);
    for (int i = 0; i < __atomic_load_n(&disk_count, __ATOMIC_ACQUIRE); i++) {
        struct ahci_disk *a = &disks[i];
        if (a->hba == c->hba && (ports & (1u << a->port_number))) ahci_poll(&a->dev);
    }
    wr(c->hba, HBA_IS, ports);                          /* after the ports' own bits */
}

/* After an error: stop the port, clear its error bits, start it again.
   Threads whose commands failed together all come here: the first does it,
   the others find it done. */
static void ahci_reset(struct blockdev *d) {
    struct ahci_disk *a = d->driver;
    mutex_lock(&a->reset_lock);
    lock_acquire(&a->lock);
    bool needed = a->stopped;
    lock_release(&a->lock);
    if (needed) {
        port_stop(a->port);
        wr(a->port, PORT_SERR, 0xFFFFFFFF);
        wr(a->port, PORT_IS, 0xFFFFFFFF);
        port_start(a->port);
        lock_acquire(&a->lock);
        a->stopped = false;
        lock_release(&a->lock);
    }
    mutex_unlock(&a->reset_lock);
}

static void ahci_give_up(struct blockdev *d) {
    struct ahci_disk *a = d->driver;
    struct blk_request *sent[MAX_SLOTS];
    mutex_lock(&a->reset_lock);
    lock_acquire(&a->lock);
    a->stopped = true;
    lock_release(&a->lock);
    port_stop(a->port);                                 /* it forgets its commands */
    lock_acquire(&a->lock);
    memcpy(sent, a->sent, sizeof(sent));
    uint32_t lost = a->running;
    a->running = 0;
    lock_release(&a->lock);
    mutex_unlock(&a->reset_lock);
    if (lost && !d->gone) kprintf_error("AHCI: %s does not answer: trying again\n", d->name);
    complete_slots(a, sent, lost, false);
}

static const struct blockdev_ops ahci_ops = {
    .reset = ahci_reset,
    .submit = ahci_submit,
    .poll = ahci_poll,
    .give_up = ahci_give_up,
};

/* IDENTIFY, in slot 0, before the port has interrupts. */
static bool identify(struct ahci_disk *a, uint64_t answer_phys) {
    if (!wait_for(a->port, PORT_TFD, TFD_BSY | TFD_DRQ, 0)) return false;
    set_prd(a, 0, 0, answer_phys, 512);
    set_command(a, 0, ATA_IDENTIFY, 0, 0, 1, false);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    wr(a->port, PORT_CI, 1);
    bool answered = wait_for(a->port, PORT_CI, 1, 0);
    return answered && !(rd(a->port, PORT_IS) & IS_TFES) && !(rd(a->port, PORT_TFD) & TFD_ERR);
}

static bool setup_port(struct ahci_disk *a, const struct controller *c, int number) {
    volatile uint8_t *port = c->hba + 0x100 + number * 0x80;
    a->hba = c->hba;
    a->port = port;
    a->port_number = number;
    if (!port_stop(port)) return false;
    uint64_t lists = 0, tables = 0, answer = 0;         /* lists: commands (1 KiB) + FIS area (256 B) */
    uint64_t table_pages = MAX_SLOTS * TABLE_BYTES / PAGE_SIZE;
    a->list = dma_alloc(c->guard, 1, PAGE_SIZE, &lists);
    a->tables = dma_alloc(c->guard, table_pages, PAGE_SIZE, &tables);
    const uint16_t *id = dma_alloc(c->guard, 1, PAGE_SIZE, &answer);
    if (!a->list || !a->tables || !id) {
        if (lists) dma_free(c->guard, lists, 1);
        if (tables) dma_free(c->guard, tables, table_pages);
        if (answer) dma_free(c->guard, answer, 1);
        return false;
    }
    a->tables_phys = tables;
    wr(port, PORT_IE, 0);
    wr(port, PORT_CLB, (uint32_t)lists);
    wr(port, PORT_CLBU, (uint32_t)(lists >> 32));
    wr(port, PORT_FB, (uint32_t)(lists + 1024));
    wr(port, PORT_FBU, (uint32_t)((lists + 1024) >> 32));
    wr(port, PORT_SERR, 0xFFFFFFFF);
    wr(port, PORT_IS, 0xFFFFFFFF);
    port_start(port);

    /* IDENTIFY: the model, and the size (words 100-103, 48-bit LBA). */
    if (!identify(a, answer)) {
        if (!port_stop(port)) return false;             /* it may still use its memory: that stays taken */
        dma_free(c->guard, answer, 1);
        dma_free(c->guard, lists, 1);
        dma_free(c->guard, tables, table_pages);
        return false;
    }
    struct blockdev *d = &a->dev;
    char model[40];
    for (int i = 0; i < 20; i++) {
        model[i * 2] = (char)(id[27 + i] >> 8);
        model[i * 2 + 1] = (char)(id[27 + i] & 0xFF);
    }
    blockdev_set_model(d, model, sizeof(model));
    uint64_t sectors = id[100] | (uint64_t)id[101] << 16 | (uint64_t)id[102] << 32 | (uint64_t)id[103] << 48;
    if (sectors == 0) sectors = id[60] | (uint32_t)id[61] << 16;
    int index = (int)(a - disks);
    memcpy(d->name, "sd", 2);
    d->name[2] = (char)('a' + index);
    d->name[3] = '\0';
    /* Words 106 and 117-118: sectors bigger than 512 bytes (item 88). */
    uint32_t size = SECTOR_SIZE;
    if ((id[106] & 0xD000) == 0x5000) size = (id[117] | (uint32_t)id[118] << 16) * 2;
    /* Words 76 and 75: NCQ, and how many commands it queues. */
    uint32_t cap = rd(c->hba, HBA_CAP);
    a->ncq = (cap & CAP_NCQ) && id[76] != 0xFFFF && (id[76] & (1u << 8));
    int depth = CAP_SLOTS(cap);
    if (a->ncq && (id[75] & 31) + 1 < depth) depth = (id[75] & 31) + 1;
    dma_free(c->guard, answer, 1);
    if (!blockdev_set_size(d, sectors, size)) {
        if (port_stop(port)) {
            dma_free(c->guard, lists, 1);
            dma_free(c->guard, tables, table_pages);
        }
        return false;
    }
    d->max_sectors = BLK_MAX_SECTORS;
    d->depth = depth;
    d->flush_alone = a->ncq;                            /* ATA: queued and other commands do not mix */
    d->no_interrupt = !c->interrupts;
    d->ops = &ahci_ops;
    d->guard = c->guard;
    d->driver = a;
    wr(port, PORT_IS, 0xFFFFFFFF);
    if (c->interrupts) wr(port, PORT_IE, IE_WANTED);
    kprintf("AHCI: %s: %s, %lu MiB, %s\n", d->name, d->model, d->sectors / 2048,
            a->ncq ? "with command queuing" : "no command queuing");
    return true;
}

static void ahci_lost(struct device *device) {
    const struct controller *c = device->data;
    for (int i = 0; i < disk_count; i++) if (disks[i].hba == c->hba) storage_disk_lost(&disks[i].dev);
}

static int probe(struct device *device) {
    if (controller_count == MAX_CONTROLLERS) return -ENOSPC;
    struct controller *c = &controllers[controller_count];
    volatile uint8_t *hba = device_map_bar(device, 5, 0, 0x100);
    if (hba == NULL) return -EIO;
    device_enable(device);
    /* The registers of the ports there are: the last one's decide how many. */
    uint32_t implemented = rd(hba, HBA_PI);
    int ports = implemented ? 32 - __builtin_clz(implemented) : 0;
    if (ports == 0 || device_map_bar(device, 5, 0, 0x100 + (uint64_t)ports * 0x80) == NULL) return -EIO;
    controller_count++;
    device->data = c;
    void *context = c;
    c->guard = device->guard;
    c->hba = hba;
    wr(hba, HBA_GHC, rd(hba, HBA_GHC) | GHC_AE);
    c->interrupts = device_interrupts(device, 1, ahci_interrupt, &context) == 1;
    if (c->interrupts) wr(hba, HBA_GHC, rd(hba, HBA_GHC) | GHC_IE);
    for (int p = 0; p < ports && disk_count < MAX_DISKS; p++) {
        if (!(implemented & (1u << p))) continue;
        volatile uint8_t *port = hba + 0x100 + p * 0x80;
        /* DET = 3: a device is there and talking; SIG: it is a disk. */
        if ((rd(port, PORT_SSTS) & 0xF) != 3 || rd(port, PORT_SIG) != SIG_SATA) continue;
        struct ahci_disk *a = &disks[disk_count];
        if (!setup_port(a, c, p)) {
            kprintf("AHCI: the disk on port %d did not answer\n", p);
            memset(a, 0, sizeof(*a));
            continue;
        }
        /* From here on its interrupts are looked at. */
        __atomic_store_n(&disk_count, disk_count + 1, __ATOMIC_RELEASE);
        blockdev_add(&a->dev);
    }
    return 0;                                           /* also without a disk */
}

static const struct driver_match matches[] = { MATCH_CLASS(0x01, 0x06, 0x01), { 0 } };   /* storage, SATA, AHCI */

const struct driver ahci_driver = {
    .name = "ahci", .class = DRIVER_DISK, .needs = DRIVER_REGISTERS | DRIVER_DMA | DRIVER_INTERRUPTS,
    .matches = matches, .probe = probe, .lost = ahci_lost,
};
