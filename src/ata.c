#include "ata.h"
#include "io.h"
#include "pci.h"
#include "print.h"
#include "mutex.h"
#include "bcache.h"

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

#define CMD_READ_SECTORS  0x20
#define CMD_WRITE_SECTORS 0x30
#define CMD_CACHE_FLUSH   0xE7
#define CMD_IDENTIFY      0xEC

static uint16_t io_base;        /* the 8 task-file registers         */
static uint16_t control_base;   /* alternate status / device control */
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
static bool find_controller(void) {
    struct pci_device ide;
    if (!pci_find(0x01, 0x01, &ide)) {
        kprintf("ATA: no IDE controller found\n");
        return false;
    }
    /* Bit 0 of the command register switches on I/O port access. */
    uint32_t command = pci_read32(ide.bus, ide.device, ide.function, 0x04);
    pci_write32(ide.bus, ide.device, ide.function, 0x04, command | 1);

    if (ide.prog_if & 0x01) {                      /* primary channel in native mode */
        io_base      = pci_read32(ide.bus, ide.device, ide.function, 0x10) & 0xFFFC;
        control_base = (pci_read32(ide.bus, ide.device, ide.function, 0x14) & 0xFFFC) + 2;
    } else {                                       /* compatibility mode */
        io_base      = 0x1F0;
        control_base = 0x3F6;
    }
    return true;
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
    for (int i = 39; i >= 0 && d->model[i] == ' '; i--) d->model[i] = '\0';   /* trim spaces */

    /* Words 60-61: how many sectors can be reached with 28-bit addresses. */
    d->sectors = id[60] | ((uint32_t)id[61] << 16);
    d->present = true;
    return true;
}

int ata_init(void) {
    if (!find_controller()) return 0;
    outb(control_base, 0x02);                      /* nIEN: no interrupts, we will poll */
    int found = 0;
    for (int drive = ATA_MASTER; drive <= ATA_SLAVE; drive++) {
        if (identify(drive)) found++;
    }
    if (found == 0) kprintf("ATA: no disks on the primary channel\n");
    return found;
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

bool ata_read_disk(int drive, uint32_t lba, uint8_t count, void *buffer) {
    if (!ata_present(drive) || count == 0 || (uint64_t)lba + count > drives[drive].sectors) return false;
    mutex_lock(&ata_lock);
    bool ok = read_sectors(drive, lba, count, buffer);
    mutex_unlock(&ata_lock);
    return ok;
}

bool ata_write_disk(int drive, uint32_t lba, uint8_t count, const void *buffer) {
    if (!ata_present(drive) || count == 0 || (uint64_t)lba + count > drives[drive].sectors) return false;
    mutex_lock(&ata_lock);
    bool ok = write_sectors(drive, lba, count, buffer);
    mutex_unlock(&ata_lock);
    return ok;
}

static bool in_range(int drive, uint32_t lba, uint8_t count) {
    return ata_present(drive) && count != 0 && (uint64_t)lba + count <= drives[drive].sectors;
}

/* Everyone else reads and writes through the block cache (bcache.c). */
bool ata_read(int drive, uint32_t lba, uint8_t count, void *buffer) {
    return in_range(drive, lba, count) && bcache_read(drive, lba, count, buffer);
}

bool ata_write(int drive, uint32_t lba, uint8_t count, const void *buffer) {
    return in_range(drive, lba, count) && bcache_write(drive, lba, count, buffer);
}
