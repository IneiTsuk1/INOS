#pragma once
#include <stdint.h>
#include <stdbool.h>

#include "blockdev.h"     /* SECTOR_SIZE */

/* The two drives an IDE channel can hold. */
#define ATA_MASTER 0
#define ATA_SLAVE  1

/* Find the IDE controller and the hard disks on its first channel.
   Returns how many disks were found (0, 1 or 2). */
int ata_init(void);

/* Facts about a disk, from the IDENTIFY command. */
bool ata_present(int drive);
const char *ata_model(int drive);
uint64_t ata_sector_count(int drive);

/* Read or write `count` sectors starting at sector `lba` of `drive`.
   Returns false on error. These go through the block cache (bcache.h). */
bool ata_read(int drive, uint32_t lba, uint8_t count, void *buffer);
bool ata_write(int drive, uint32_t lba, uint8_t count, const void *buffer);

/* Register the drives found as block devices "ata0" and "ata1" (after
   the block cache is ready). ata_blockdev gives one, or NULL. */
void ata_register(void);
struct blockdev;
struct blockdev *ata_blockdev(int drive);

/* The same, straight to the disk: only the driver ops call these. */
bool ata_read_disk(int drive, uint32_t lba, uint8_t count, void *buffer);
bool ata_write_disk(int drive, uint32_t lba, uint8_t count, const void *buffer);

/* DMA (bus mastering): used when the controller can do it. */
bool ata_dma(void);                 /* in use now? */
bool ata_set_dma(bool on);          /* false if asked for DMA it cannot do */

struct ata_stats {
    uint64_t dma_sectors, pio_sectors;
    uint64_t resets;                /* after errors (blockdev.c retries) */
};
void ata_get_stats(struct ata_stats *out);
