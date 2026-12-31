#include <stddef.h>
#include "ramdisk.h"
#include "blockdev.h"
#include "limine.h"
#include "memory.h"
#include "pmm.h"
#include "print.h"
#include "string.h"

/* Ask for the files that limine.conf names beside the kernel. */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_module_request module_request = {
    .id = LIMINE_MODULE_REQUEST_ID,
    .revision = 0,
};

static struct blockdev ram;
static bool added, discarded;

/* The first one, the only one we know what to do with. Its memory is in the
   direct map, writable, and starts on a page. */
static const struct limine_file *image(void) {
    if (discarded || module_request.response == NULL || module_request.response->module_count == 0) return NULL;
    const struct limine_file *f = module_request.response->modules[0];
    return f->size >= SECTOR_SIZE ? f : NULL;
}

bool ramdisk_there(void) {
    return image() != NULL;
}

static bool ram_read(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer) {
    memcpy(buffer, (const uint8_t *)d->driver + lba * SECTOR_SIZE, (size_t)count * SECTOR_SIZE);
    return true;
}

static bool ram_write(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer) {
    memcpy((uint8_t *)d->driver + lba * SECTOR_SIZE, buffer, (size_t)count * SECTOR_SIZE);
    return true;
}

static const struct blockdev_ops ram_ops = { .read = ram_read, .write = ram_write };

bool ramdisk_add(void) {
    const struct limine_file *f = image();
    if (f == NULL || added) return added;
    static const char model[] = "a copy in memory";
    memcpy(ram.name, "ram0", 5);
    blockdev_set_model(&ram, model, sizeof(model) - 1);
    if (!blockdev_set_size(&ram, f->size / SECTOR_SIZE, SECTOR_SIZE)) return false;
    ram.max_sectors = BLK_MAX_SECTORS;
    ram.ops = &ram_ops;
    ram.driver = f->address;
    return added = blockdev_add(&ram);
}

void ramdisk_discard(void) {
    const struct limine_file *f = image();
    if (f == NULL || added) return;
    uint64_t start = align_up((uint64_t)f->address - hhdm_offset);
    uint64_t end = align_down((uint64_t)f->address - hhdm_offset + f->size);
    discarded = true;
    kprintf("ram0: not needed: %lu MiB of memory given back\n", pmm_release_reserved(start, end) / 256);
}
