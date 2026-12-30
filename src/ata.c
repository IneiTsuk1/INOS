#include "ata.h"
#include "io.h"
#include "print.h"
#include "mutex.h"
#include "blockdev.h"
#include "driver.h"
#include "dma.h"
#include "irq.h"
#include "memory.h"
#include "pmm.h"
#include "thread.h"
#include "vmm.h"
#include "string.h"
#include "tsc.h"
#include "inos/errno.h"

/* Registers of an ATA channel, as offsets from its I/O base. */
#define REG_DATA        0   /* 16-bit: sector data goes through here   */
#define REG_ERROR       1
#define REG_SECTORS     2   /* how many sectors                         */
#define REG_LBA_LOW     3   /* sector number, bits 0-7                  */
#define REG_LBA_MID     4   /*                bits 8-15                 */
#define REG_LBA_HIGH    5   /*                bits 16-23                */
#define REG_DRIVE       6   /* drive select, and LBA bits 24-27         */
#define REG_STATUS      7   /* read: status                             */
#define REG_COMMAND     7   /* write: command                           */

/* Bits in the status register. */
#define STATUS_ERR  0x01    /* the last command failed                  */
#define STATUS_DRQ  0x08    /* data is ready to move                    */
#define STATUS_DF   0x20    /* drive fault                              */
#define STATUS_BSY  0x80    /* busy: ignore every other bit             */

#define CMD_READ_DMA      0xC8
#define CMD_WRITE_DMA     0xCA
#define CMD_READ_SECTORS  0x20
#define CMD_WRITE_SECTORS 0x30
#define CMD_CACHE_FLUSH   0xE7
#define CMD_IDENTIFY      0xEC

static uint16_t io_base;        /* the 8 task-file registers         */
static uint16_t control_base;   /* alternate status / device control */
static struct device_guard *guard;
static uint16_t busmaster_base; /* the primary channel's bus master DMA registers, or 0 */
/* What IDENTIFY told us about each drive. */
struct drive_info {
    bool present;
    char model[41];
    uint64_t sectors;
};
static struct drive_info drives[2];

/* Both drives sit on one channel, and a command is several port writes and
   reads in a row, so only one thread at a time may talk to it (step 36). */
static struct mutex ata_lock;
MUTEX_STATS(ata, &ata_lock, "ata disk");

static void dma_init(void);     /* bus master DMA, below */

/* Reading the alternate status register 4 times takes about 400 ns:
   the time a drive needs before its status is valid after a change. */
static void delay_400ns(void) {
    for (int i = 0; i < 4; i++) inb(control_base);
}

/* Wait until the drive is not busy. Then return its status. */
static uint8_t wait_not_busy(void) {
    uint8_t status;
    for (uint32_t tries = 0; tries < 10000000; tries++) {
        status = inb(io_base + REG_STATUS);
        if (!(status & STATUS_BSY)) return status;
    }
    return STATUS_ERR;   /* gave up: report it as an error */
}

/* Wait until the drive has data for us (or wants data from us). */
static bool wait_data_ready(void) {
    uint8_t status = wait_not_busy();
    if (status & (STATUS_ERR | STATUS_DF)) return false;
    return status & STATUS_DRQ;
}

/* Choose the controller's ports. In "compatibility mode" the primary channel
   uses the old fixed ports; in "native mode" its BARs say where they are. */
static bool find_ports(struct device *device) {
    const struct pci_device ide = device->pci;
    guard = device->guard;
    device_enable(device);

    /* prog_if bit 7: the controller can do bus master DMA. BAR 4 holds
       its registers: 8 bytes for the primary channel, then the secondary. */
    if (ide.prog_if & 0x80) {
        uint32_t bar4 = pci_read32(ide.bus, ide.device, ide.function, 0x20);
        if (bar4 & 1) busmaster_base = (uint16_t)(bar4 & 0xFFFC);
    }

    if (ide.prog_if & 0x01) {                      /* primary channel in native mode */
        io_base      = pci_read32(ide.bus, ide.device, ide.function, 0x10) & 0xFFFC;
        control_base = (pci_read32(ide.bus, ide.device, ide.function, 0x14) & 0xFFFC) + 2;
    } else {                                       /* compatibility mode */
        io_base      = 0x1F0;
        control_base = 0x3F6;
    }
    return io_base != 0;
}

/* Ask one drive to describe itself. Fills in drives[drive]. */
static bool identify(int drive) {
    /* Drive select: 0xA0 for the master, 0xB0 for the slave. */
    outb(io_base + REG_DRIVE, drive == ATA_MASTER ? 0xA0 : 0xB0);
    delay_400ns();
    if (inb(io_base + REG_STATUS) == 0xFF) return false;    /* nothing on the bus */

    /* IDENTIFY: the drive answers with 256 words describing itself. */
    outb(io_base + REG_SECTORS, 0);
    outb(io_base + REG_LBA_LOW, 0);
    outb(io_base + REG_LBA_MID, 0);
    outb(io_base + REG_LBA_HIGH, 0);
    outb(io_base + REG_COMMAND, CMD_IDENTIFY);
    delay_400ns();
    if (inb(io_base + REG_STATUS) == 0) return false;       /* no such drive */
    wait_not_busy();
    if (inb(io_base + REG_LBA_MID) || inb(io_base + REG_LBA_HIGH)) {
        return false;                                       /* not a hard disk (a CD drive?) */
    }
    if (!wait_data_ready()) return false;
    uint16_t id[256];
    for (int i = 0; i < 256; i++) id[i] = inw(io_base + REG_DATA);

    struct drive_info *d = &drives[drive];
    /* Words 27-46: the model name, two characters per word, high byte first. */
    for (int i = 0; i < 20; i++) {
        d->model[i * 2]     = id[27 + i] >> 8;
        d->model[i * 2 + 1] = id[27 + i] & 0xFF;
    }

    /* Words 60-61: how many sectors can be reached with 28-bit addresses. Past
       that many, a command would go to another sector. */
    d->sectors = id[60] | ((uint32_t)id[61] << 16);
    if (d->sectors > 1u << 28) d->sectors = 1u << 28;
    d->present = true;
    return true;
}

static void add_disks(void);

static int probe(struct device *device) {
    if (guard != NULL) return -ENODEV;             /* this file knows one controller */
    if (!find_ports(device)) return -EIO;
    outb(control_base, 0x02);                      /* nIEN: no interrupts, we will poll */
    int found = 0;
    for (int drive = ATA_MASTER; drive <= ATA_SLAVE; drive++) {
        if (identify(drive)) found++;
    }
    if (found == 0) kprintf("ATA: no disks on the primary channel\n");
    else dma_init();
    add_disks();
    return 0;
}

bool ata_present(int drive) { return (drive == ATA_MASTER || drive == ATA_SLAVE) && drives[drive].present; }
const char *ata_model(int drive) { return drives[drive].model; }
uint64_t ata_sector_count(int drive) { return drives[drive].sectors; }

/* Tell the drive which sectors the next command is about (28-bit LBA). */
static void select_sectors(int drive, uint32_t lba, uint8_t count) {
    wait_not_busy();
    /* 0xE0: master in LBA mode; 0xF0: slave in LBA mode. */
    uint8_t select = drive == ATA_MASTER ? 0xE0 : 0xF0;
    outb(io_base + REG_DRIVE, select | ((lba >> 24) & 0x0F));
    delay_400ns();
    outb(io_base + REG_SECTORS, count);
    outb(io_base + REG_LBA_LOW,  lba & 0xFF);
    outb(io_base + REG_LBA_MID,  (lba >> 8) & 0xFF);
    outb(io_base + REG_LBA_HIGH, (lba >> 16) & 0xFF);
}

static bool read_sectors(int drive, uint32_t lba, uint8_t count, void *buffer) {
    uint16_t *words = buffer;
    select_sectors(drive, lba, count);
    outb(io_base + REG_COMMAND, CMD_READ_SECTORS);
    for (int s = 0; s < count; s++) {
        delay_400ns();
        if (!wait_data_ready()) return false;
        for (int i = 0; i < 256; i++) *words++ = inw(io_base + REG_DATA);
    }
    return true;
}

static bool write_sectors(int drive, uint32_t lba, uint8_t count, const void *buffer) {
    const uint16_t *words = buffer;
    select_sectors(drive, lba, count);
    outb(io_base + REG_COMMAND, CMD_WRITE_SECTORS);
    for (int s = 0; s < count; s++) {
        delay_400ns();
        if (!wait_data_ready()) return false;
        for (int i = 0; i < 256; i++) outw(io_base + REG_DATA, *words++);
    }
    /* Make the drive save its cache to the disk itself before we say "done". */
    outb(io_base + REG_COMMAND, CMD_CACHE_FLUSH);
    return !(wait_not_busy() & (STATUS_ERR | STATUS_DF));
}

/* ---- Bus master DMA ------------------------------------------------------

   With PIO above, the CPU itself moves every 16-bit word through a port:
   256 port reads per sector, while the thread waits and the CPU can do
   nothing else. With DMA the controller copies the sectors into memory on
   its own and raises IRQ 14 when it is done; meanwhile the thread sleeps
   and its CPU runs something else.

   The controller learns where to put the data from a table in memory, the
   PRDT: one entry per piece of physically contiguous memory, each with a
   32-bit physical address and a byte count. A buffer that the kernel sees
   as one block may be scattered over many physical pages, so we make an
   entry for each page it touches. */

#define BM_COMMAND     0        /* bit 0 starts, bit 3: the device writes memory */
#define BM_STATUS      2        /* bit 0 active, bit 1 error, bit 2 interrupt    */
#define BM_PRDT        4        /* the PRDT's physical address                   */
#define BM_START       0x01
#define BM_TO_MEMORY   0x08
#define BM_ACTIVE      0x01
#define BM_ERROR       0x02
#define BM_INTERRUPT   0x04
#define PRD_LAST       0x8000   /* in the flags: the last entry of the table */
#define PRD_MAX        64       /* 255 sectors span at most 33 pages         */
#define CONTROL_NIEN   0x02     /* device control: no interrupts from the drive */

struct prd {
    uint32_t address;           /* physical, below 4 GiB, even      */
    uint16_t bytes;             /* even; 0 would mean 64 KiB        */
    uint16_t flags;
} __attribute__((packed));

static struct prd *prdt;        /* one page from dma_alloc */
static uint32_t prdt_phys;
static bool dma_ready;          /* the controller can do it, and the test read worked */
static bool dma_wanted = true;  /* the dma command can switch it off */
static struct ata_stats stats;

/* Set by the IRQ 14 handler, waited for by dma_transfer. */
static volatile bool dma_done;
static struct thread *volatile dma_waiter;

static void ata_irq(void) {
    if (busmaster_base == 0) return;
    uint8_t status = inb(busmaster_base + BM_STATUS);
    if (!(status & BM_INTERRUPT)) return;       /* not ours */
    outb(busmaster_base + BM_STATUS, BM_INTERRUPT);     /* write 1 to clear */
    inb(io_base + REG_STATUS);                  /* the drive lowers its IRQ line */
    dma_done = true;
    struct thread *t = dma_waiter;
    if (t) thread_unblock(t);
}

/* Fill the PRDT for `bytes` bytes at `buffer`. False if it cannot be
   done (an odd address, or memory above 4 GiB): then use PIO. */
static bool build_prdt(void *buffer, uint32_t bytes) {
    uint64_t virt = (uint64_t)buffer;
    if (virt & 1) return false;
    int n = 0;
    while (bytes > 0) {
        uint64_t phys = vmm_translate(virt);
        uint32_t chunk = PAGE_SIZE - (uint32_t)(virt & (PAGE_SIZE - 1));
        if (chunk > bytes) chunk = bytes;
        if (phys == 0 || phys + chunk > 0x100000000ull || n == PRD_MAX) return false;
        /* The next piece continues this one in physical memory too? Grow it
           (an entry may not cross a 64 KiB boundary, so stop there). */
        if (n > 0 && prdt[n - 1].address + prdt[n - 1].bytes == phys &&
            (phys & 0xFFFF) != 0 && prdt[n - 1].bytes + chunk < 0x10000) {
            prdt[n - 1].bytes = (uint16_t)(prdt[n - 1].bytes + chunk);
        } else {
            prdt[n++] = (struct prd){ (uint32_t)phys, (uint16_t)chunk, 0 };
        }
        virt += chunk;
        bytes -= chunk;
    }
    prdt[n - 1].flags = PRD_LAST;
    return true;
}

/* Let the controller reach the pieces in the PRDT, or no more. */
static void forbid_prdt(int count) {
    for (int i = 0; i < count; i++) dma_forbid(guard, prdt[i].address, prdt[i].bytes);
    dma_flush(guard);
}

/* Returns how many pieces there are; 0 if it cannot be done. */
static int allow_prdt(bool device_writes) {
    for (int i = 0; ; i++) {
        if (!dma_allow(guard, prdt[i].address, prdt[i].bytes, device_writes)) {
            forbid_prdt(i);
            return 0;
        }
        if (prdt[i].flags & PRD_LAST) return i + 1;
    }
}

/* Run one DMA command, and sleep until IRQ 14 says it is done. With
   `poll` (the test at boot), spin until the IRQ handler has run instead:
   that checks the interrupt reaches us, which the sleeping way needs. */
static bool run_dma(int drive, uint32_t lba, uint8_t count, bool write, bool poll) {
    outl(busmaster_base + BM_PRDT, prdt_phys);
    outb(busmaster_base + BM_COMMAND, write ? 0 : BM_TO_MEMORY);   /* stopped, direction set */
    outb(busmaster_base + BM_STATUS, BM_ERROR | BM_INTERRUPT);       /* clear old flags */

    select_sectors(drive, lba, count);
    dma_done = false;
    dma_waiter = poll ? NULL : thread_current();
    outb(control_base, 0);                          /* the drive may interrupt now */
    outb(io_base + REG_COMMAND, write ? CMD_WRITE_DMA : CMD_READ_DMA);
    outb(busmaster_base + BM_COMMAND, (write ? 0 : BM_TO_MEMORY) | BM_START);

    bool ok = true;
    if (poll) {
        for (uint32_t tries = 0; !dma_done; tries++) {
            if (inb(busmaster_base + BM_STATUS) & BM_ERROR || tries == 100000000) {
                ok = false;
                break;
            }
            __asm__ volatile ("pause");
        }
    } else {
        /* thread_block returns early if the interrupt already came (it
           leaves a note), and may return for another wake-up: so loop. */
        uint64_t start = tsc_now();
        while (!dma_done && ok) {
            thread_block_timeout(100 * 1000000ull);
            ok = tsc_to_us(tsc_now() - start) < BLOCKDEV_TIMEOUT_MS * 1000ull && !guard_is_cut(guard);
        }
        ok = dma_done;
    }
    outb(busmaster_base + BM_COMMAND, 0);           /* stop the engine */
    dma_waiter = NULL;
    outb(control_base, CONTROL_NIEN);
    uint8_t bm = inb(busmaster_base + BM_STATUS);
    uint8_t status = wait_not_busy();
    if (!ok || (bm & BM_ERROR) || (status & (STATUS_ERR | STATUS_DF))) return false;
    if (write) {
        outb(io_base + REG_COMMAND, CMD_CACHE_FLUSH);
        if (wait_not_busy() & (STATUS_ERR | STATUS_DF)) return false;
    }
    return true;
}

static bool dma_transfer(int drive, uint32_t lba, uint8_t count, void *buffer, bool write, bool poll) {
    if (!build_prdt(buffer, (uint32_t)count * SECTOR_SIZE)) return false;
    int pieces = allow_prdt(!write);
    if (pieces == 0) return false;
    bool ok = run_dma(drive, lba, count, write, poll);
    forbid_prdt(pieces);
    return ok;
}

/* The controller was cut off: it reaches no memory, but we can still fetch every
   word from its ports. */
static void ata_lost(struct device *device) {
    (void)device;
    dma_ready = false;
    kprintf_error("ATA: going on without DMA\n");
}

/* At boot: set up the PRDT and IRQ 14, then read the first sectors of
   disk 0 both ways. DMA is used only if it gives the same bytes. */
static void dma_init(void) {
    if (busmaster_base == 0) {
        kprintf("ATA: the controller cannot do DMA; using PIO\n");
        return;
    }
    uint64_t page = 0, a = pmm_alloc_page(), b = pmm_alloc_page();
    prdt = dma_alloc(guard, 1, PAGE_SIZE, &page);
    if (!prdt || !a || !b || page >= 0x100000000ull || !irq_register(14, ata_irq)) {
        if (prdt) dma_free(guard, page, 1);
        if (a) pmm_free_page(a);
        if (b) pmm_free_page(b);
        return;
    }
    prdt_phys = (uint32_t)page;
    int drive = ata_present(ATA_MASTER) ? ATA_MASTER : ATA_SLAVE;
    uint8_t *with_pio = phys_to_virt(a), *with_dma = phys_to_virt(b);
    memset(with_dma, 0xEE, PAGE_SIZE);
    mutex_lock(&ata_lock);
    bool ok = read_sectors(drive, 0, 8, with_pio) &&
              dma_transfer(drive, 0, 8, with_dma, false, true) &&
              memcmp(with_pio, with_dma, PAGE_SIZE) == 0;
    mutex_unlock(&ata_lock);
    pmm_free_page(a);
    pmm_free_page(b);
    dma_ready = ok;
    kprintf("ATA: bus master DMA at port 0x%x: %s\n", busmaster_base,
            ok ? "works, using it" : "test read failed, using PIO");
}

bool ata_read_disk(int drive, uint32_t lba, uint8_t count, void *buffer) {
    if (!ata_present(drive) || count == 0 || (uint64_t)lba + count > drives[drive].sectors) return false;
    mutex_lock(&ata_lock);
    bool ok;
    if (dma_ready && dma_wanted && dma_transfer(drive, lba, count, buffer, false, false)) {
        ok = true;
        stats.dma_sectors += count;
    } else {
        ok = read_sectors(drive, lba, count, buffer);
        stats.pio_sectors += count;
    }
    mutex_unlock(&ata_lock);
    return ok;
}

bool ata_write_disk(int drive, uint32_t lba, uint8_t count, const void *buffer) {
    if (!ata_present(drive) || count == 0 || (uint64_t)lba + count > drives[drive].sectors) return false;
    mutex_lock(&ata_lock);
    bool ok;
    if (dma_ready && dma_wanted && dma_transfer(drive, lba, count, (void *)buffer, true, false)) {
        ok = true;
        stats.dma_sectors += count;
    } else {
        ok = write_sectors(drive, lba, count, buffer);
        stats.pio_sectors += count;
    }
    mutex_unlock(&ata_lock);
    return ok;
}

bool ata_dma(void) {
    return dma_ready && dma_wanted;
}

bool ata_set_dma(bool on) {
    if (on && !dma_ready) return false;
    dma_wanted = on;
    return true;
}

void ata_get_stats(struct ata_stats *out) {
    mutex_lock(&ata_lock);
    *out = stats;
    mutex_unlock(&ata_lock);
}

/* ---- As block devices ----------------------------------------------------

   Each drive found becomes a block device, "ata0" (master) and "ata1"
   (slave). Everyone reads and writes through blockdev.c and the block
   cache; these are the driver calls at the bottom. */

static struct blockdev ata_devices[2];

static bool ata_dev_read(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer) {
    return ata_read_disk((int)(uintptr_t)d->driver, (uint32_t)lba, (uint8_t)count, buffer);
}

static bool ata_dev_write(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer) {
    return ata_write_disk((int)(uintptr_t)d->driver, (uint32_t)lba, (uint8_t)count, buffer);
}

/* After an error: a software reset of the channel (SRST in the device
   control register), which takes both drives back to a known state. */
static void ata_dev_reset(struct blockdev *d) {
    (void)d;
    mutex_lock(&ata_lock);
    outb(control_base, CONTROL_NIEN | 0x04);        /* SRST on */
    for (int i = 0; i < 4; i++) delay_400ns();      /* at least 5 us */
    outb(control_base, CONTROL_NIEN);               /* SRST off */
    for (int i = 0; i < 20; i++) delay_400ns();
    wait_not_busy();
    if (busmaster_base) {
        outb(busmaster_base + BM_COMMAND, 0);
        outb(busmaster_base + BM_STATUS, BM_ERROR | BM_INTERRUPT);
    }
    stats.resets++;
    mutex_unlock(&ata_lock);
}

static const struct blockdev_ops ata_ops = {
    .read = ata_dev_read,
    .write = ata_dev_write,
    .flush = NULL,          /* every write already ends with CACHE FLUSH */
    .reset = ata_dev_reset,
};

static void add_disks(void) {
    for (int drive = ATA_MASTER; drive <= ATA_SLAVE; drive++) {
        if (!drives[drive].present) continue;
        struct blockdev *d = &ata_devices[drive];
        d->name[0] = 'a'; d->name[1] = 't'; d->name[2] = 'a';
        d->name[3] = (char)('0' + drive); d->name[4] = '\0';
        blockdev_set_model(d, drives[drive].model, 40);
        if (!blockdev_set_size(d, drives[drive].sectors, SECTOR_SIZE)) {
            drives[drive].present = false;
            continue;
        }
        d->max_sectors = 255;               /* the sector count register is 8 bits */
        d->ops = &ata_ops;
        d->driver = (void *)(uintptr_t)drive;
        blockdev_add(d);
    }
}

static const struct driver_match matches[] = { MATCH_CLASS(0x01, 0x01, MATCH_ANY), { 0 } };  /* storage, IDE */

/* Its interrupt is the old IRQ 14 (irq.h), not a message. */
const struct driver ata_driver = {
    .name = "ata", .class = DRIVER_DISK, .needs = DRIVER_PORTS | DRIVER_DMA,
    .matches = matches, .probe = probe, .lost = ata_lost,
};

struct blockdev *ata_blockdev(int drive) {
    if (!ata_present(drive) || ata_devices[drive].ops == NULL) return NULL;
    return &ata_devices[drive];
}

/* The old interface: whole drives by number, through the cache. */
bool ata_read(int drive, uint32_t lba, uint8_t count, void *buffer) {
    return blockdev_read(ata_blockdev(drive), lba, count, buffer);
}

bool ata_write(int drive, uint32_t lba, uint8_t count, const void *buffer) {
    return blockdev_write(ata_blockdev(drive), lba, count, buffer);
}
