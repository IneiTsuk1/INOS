#include "ahci.h"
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

/* An AHCI controller has up to 32 ports, one disk each. Its registers are
   memory (BAR 5): a global part, then 128 bytes per port. To run a
   command on a port, the driver fills in:
   - a command header (in the port's command list): where the command
     table is, how many PRD entries it has, and whether it writes;
   - the command table: the ATA command itself as a 20-byte "FIS", then
     the PRD table, one entry per piece of physically contiguous memory;
   and sets the slot's bit in the port's Command Issue register. The
   controller clears the bit when the command is done. This driver uses
   slot 0 only (one command at a time per disk) and polls for the end. */

/* Global registers. */
#define HBA_CAP  0x00
#define HBA_GHC  0x04
#define HBA_PI   0x0C                   /* ports implemented, one bit each */
#define GHC_AE   (1u << 31)             /* AHCI mode (not the old IDE one) */

/* Port registers, at 0x100 + port * 0x80. */
#define PORT_CLB   0x00                 /* command list address    */
#define PORT_CLBU  0x04
#define PORT_FB    0x08                 /* received-FIS area       */
#define PORT_FBU   0x0C
#define PORT_IS    0x10                 /* interrupt status        */
#define PORT_CMD   0x18
#define PORT_TFD   0x20                 /* the disk's status, error */
#define PORT_SIG   0x24
#define PORT_SSTS  0x28
#define PORT_SERR  0x30
#define PORT_CI    0x38                 /* command issue           */

#define CMD_ST   (1u << 0)              /* start processing commands */
#define CMD_FRE  (1u << 4)              /* receive FISes             */
#define CMD_FR   (1u << 14)
#define CMD_CR   (1u << 15)
#define IS_TFES  (1u << 30)             /* task file error           */
#define TFD_BSY  0x80
#define TFD_DRQ  0x08
#define TFD_ERR  0x01
#define SIG_SATA 0x00000101             /* an ATA disk (not ATAPI) */

#define ATA_READ_DMA_EXT   0x25
#define ATA_WRITE_DMA_EXT  0x35
#define ATA_FLUSH_EXT      0xEA
#define ATA_IDENTIFY       0xEC
#define FIS_H2D            0x27

#define MAX_PRDS     64
#define MAX_SECTORS  128                /* 64 KiB per command */
#define MAX_DISKS    8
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
    volatile uint8_t *port;             /* its registers */
    struct command_header *list;        /* 32 headers; we use the first */
    struct command_table *table;
    uint64_t table_phys;
    uint8_t *bounce;                    /* for buffers that are not word aligned */
    struct mutex lock;
};

_Static_assert(sizeof(struct command_table) <= PAGE_SIZE, "a command table fits in one page");

static struct ahci_disk disks[MAX_DISKS];
static int disk_count;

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

/* Fill the PRD table for `bytes` at `buffer`: one entry per physical
   piece. False if it cannot be described (an odd address, too many
   pieces). */
static bool build_prdt(struct ahci_disk *a, void *buffer, uint32_t bytes, uint16_t *count) {
    uint64_t virt = (uint64_t)buffer;
    if (virt & 1) return false;
    int n = 0;
    while (bytes > 0) {
        uint64_t phys = vmm_translate(virt);
        uint32_t chunk = PAGE_SIZE - (uint32_t)(virt & (PAGE_SIZE - 1));
        if (chunk > bytes) chunk = bytes;
        if (phys == 0) return false;
        if (n > 0) {
            struct prd *last = &a->table->prdt[n - 1];
            uint64_t end = ((uint64_t)last->address_high << 32 | last->address_low) + (last->bytes + 1);
            if (end == phys && last->bytes + 1 + chunk <= (4u << 20)) {
                last->bytes += chunk;                          /* it continues the last piece */
                virt += chunk;
                bytes -= chunk;
                continue;
            }
        }
        if (n == MAX_PRDS) return false;
        a->table->prdt[n++] = (struct prd){ (uint32_t)phys, (uint32_t)(phys >> 32), 0, chunk - 1 };
        virt += chunk;
        bytes -= chunk;
    }
    *count = (uint16_t)n;
    return true;
}

/* Run one ATA command on slot 0 and wait for it. */
static bool run(struct ahci_disk *a, uint8_t command, uint64_t lba, uint32_t count,
                void *buffer, uint32_t bytes, bool write) {
    volatile uint8_t *port = a->port;
    if (!wait_for(port, PORT_TFD, TFD_BSY | TFD_DRQ, 0)) return false;
    memset(a->table, 0, 128);
    uint16_t prds = 0;
    if (bytes && !build_prdt(a, buffer, bytes, &prds)) return false;
    uint8_t *fis = a->table->fis;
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
    fis[12] = (uint8_t)count;
    fis[13] = (uint8_t)(count >> 8);
    struct command_header *h = &a->list[0];
    h->flags = (uint16_t)(5 | (write ? 1u << 6 : 0));   /* a 5-dword FIS */
    h->prdt_length = prds;
    h->bytes_done = 0;
    h->table_low = (uint32_t)a->table_phys;
    h->table_high = (uint32_t)(a->table_phys >> 32);
    wr(port, PORT_IS, 0xFFFFFFFF);                      /* clear old status */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    wr(port, PORT_CI, 1);
    uint64_t start = timer_ticks();
    for (uint32_t spins = 0; rd(port, PORT_CI) & 1; spins++) {
        if (rd(port, PORT_IS) & IS_TFES) return false;
        if (timer_ticks() - start > TIMEOUT_TICKS) return false;
        if (spins < 1000) __asm__ volatile ("pause");
        else thread_yield();
    }
    return !(rd(port, PORT_IS) & IS_TFES) && !(rd(port, PORT_TFD) & TFD_ERR);
}

static bool io(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer, bool write) {
    struct ahci_disk *a = d->driver;
    uint32_t bytes = count * SECTOR_SIZE;
    mutex_lock(&a->lock);
    bool bounce = ((uint64_t)buffer & 1) != 0;
    if (bounce && write) memcpy(a->bounce, buffer, bytes);
    bool ok = run(a, write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT, lba, count,
                  bounce ? a->bounce : buffer, bytes, write);
    if (ok && bounce && !write) memcpy(buffer, a->bounce, bytes);
    mutex_unlock(&a->lock);
    return ok;
}

static bool ahci_read(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer) {
    return io(d, lba, count, buffer, false);
}

static bool ahci_write(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer) {
    return io(d, lba, count, (void *)buffer, true);
}

static bool ahci_flush(struct blockdev *d) {
    struct ahci_disk *a = d->driver;
    mutex_lock(&a->lock);
    bool ok = run(a, ATA_FLUSH_EXT, 0, 0, NULL, 0, false);
    mutex_unlock(&a->lock);
    return ok;
}

/* After an error: stop the port, clear its error bits, start it again. */
static void ahci_reset(struct blockdev *d) {
    struct ahci_disk *a = d->driver;
    mutex_lock(&a->lock);
    port_stop(a->port);
    wr(a->port, PORT_SERR, 0xFFFFFFFF);
    wr(a->port, PORT_IS, 0xFFFFFFFF);
    port_start(a->port);
    mutex_unlock(&a->lock);
}

static const struct blockdev_ops ahci_ops = {
    .read = ahci_read,
    .write = ahci_write,
    .flush = ahci_flush,
    .reset = ahci_reset,
};

static bool setup_port(struct ahci_disk *a, volatile uint8_t *port) {
    a->port = port;
    if (!port_stop(port)) return false;
    uint64_t lists = pmm_alloc_page();                  /* command list (1 KiB) + FIS area (256 B) */
    uint64_t table = pmm_alloc_page();                  /* 1152 bytes: header, 64 PRDs */
    uint64_t bounce = pmm_alloc_contiguous(MAX_SECTORS * SECTOR_SIZE / PAGE_SIZE, PAGE_SIZE);
    if (!lists || !table || !bounce) {
        if (lists) pmm_free_page(lists);
        if (table) pmm_free_page(table);
        if (bounce) pmm_free_contiguous(bounce, MAX_SECTORS * SECTOR_SIZE / PAGE_SIZE);
        return false;
    }
    memset(phys_to_virt(lists), 0, PAGE_SIZE);
    memset(phys_to_virt(table), 0, PAGE_SIZE);
    a->list = phys_to_virt(lists);
    a->table = phys_to_virt(table);
    a->table_phys = table;
    a->bounce = phys_to_virt(bounce);
    wr(port, PORT_CLB, (uint32_t)lists);
    wr(port, PORT_CLBU, (uint32_t)(lists >> 32));
    wr(port, PORT_FB, (uint32_t)(lists + 1024));
    wr(port, PORT_FBU, (uint32_t)((lists + 1024) >> 32));
    wr(port, PORT_SERR, 0xFFFFFFFF);
    wr(port, PORT_IS, 0xFFFFFFFF);
    port_start(port);

    /* IDENTIFY: the model, and the size (words 100-103, 48-bit LBA). */
    uint16_t *id = (uint16_t *)a->bounce;
    if (!run(a, ATA_IDENTIFY, 0, 0, id, 512, false)) return false;
    struct blockdev *d = &a->dev;
    for (int i = 0; i < 20; i++) {
        d->model[i * 2] = (char)(id[27 + i] >> 8);
        d->model[i * 2 + 1] = (char)(id[27 + i] & 0xFF);
    }
    d->model[40] = '\0';
    for (int i = 39; i >= 0 && d->model[i] == ' '; i--) d->model[i] = '\0';
    uint64_t sectors = id[100] | (uint64_t)id[101] << 16 | (uint64_t)id[102] << 32 | (uint64_t)id[103] << 48;
    if (sectors == 0) sectors = id[60] | (uint32_t)id[61] << 16;
    int index = (int)(a - disks);
    memcpy(d->name, "sd", 2);
    d->name[2] = (char)('a' + index);
    d->name[3] = '\0';
    d->sectors = sectors;
    d->max_sectors = MAX_SECTORS;
    d->ops = &ahci_ops;
    d->driver = a;
    kprintf("AHCI: %s: %s, %lu MiB\n", d->name, d->model, sectors / 2048);
    return true;
}

int ahci_init(void) {
    struct pci_device pci;
    for (int c = 0; pci_find_nth(0x01, 0x06, 0x01, c, &pci); c++) {
        uint64_t abar = pci_bar_address(&pci, 5);
        if (abar == 0) continue;
        pci_enable(&pci);
        volatile uint8_t *hba = pci_map_mmio(abar, 0x1100);
        if (hba == NULL) continue;
        wr(hba, HBA_GHC, rd(hba, HBA_GHC) | GHC_AE);
        uint32_t implemented = rd(hba, HBA_PI);
        for (int p = 0; p < 32 && disk_count < MAX_DISKS; p++) {
            if (!(implemented & (1u << p))) continue;
            volatile uint8_t *port = hba + 0x100 + p * 0x80;
            /* DET = 3: a device is there and talking; SIG: it is a disk. */
            if ((rd(port, PORT_SSTS) & 0xF) != 3 || rd(port, PORT_SIG) != SIG_SATA) continue;
            struct ahci_disk *a = &disks[disk_count];
            if (!setup_port(a, port)) {
                kprintf("AHCI: the disk on port %d did not answer\n", p);
                continue;
            }
            disk_count++;
            blockdev_add(&a->dev);
        }
    }
    return disk_count;
}
