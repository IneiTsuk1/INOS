/* Commands about disks: their sectors, what is mounted, and the cache. */
#include "shell.h"
#include "ata.h"
#include "bcache.h"
#include "blockdev.h"
#include "inos/errno.h"
#include "line.h"
#include "path.h"
#include "print.h"
#include "storage.h"
#include "string.h"
#include "vfs.h"

/* disk [fail DEVICE N]: every block device, its size and error counts.
   "fail" makes the device's next N transfers fail, to try the error
   handling (item 41): retries, the message, read-only after too many. */
static void cmd_disk(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "fail") == 0) {
        struct blockdev *d = blockdev_find(argv[2]);
        uint32_t n;
        if (d == NULL || d->parent || !shell_parse_number(argv[3], &n)) {
            shell_error("disk: no such whole disk, or a bad count\n");
            return;
        }
        __atomic_store_n(&d->fail_next, n, __ATOMIC_RELAXED);
        kprintf("The next %u transfers on %s will fail.\n", n, d->name);
        return;
    }
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    blockdev_list();
}

/* sector [DEVICE] N: show sector N, 16 bytes per line in hex, then the
   same bytes as text. The device is ata0 if not named. */
static struct blockdev *device_and_number(int argc, char **argv, int *next, uint32_t *n) {
    struct blockdev *d = NULL;
    int i = 1;
    if (argc > 2 && (d = blockdev_find(argv[1])) != NULL) i = 2;
    else d = blockdev_find("ata0");
    if (argc <= i || !shell_parse_number(argv[i], n)) return NULL;
    *next = i + 1;
    return d;
}

static void cmd_sector(int argc, char **argv) {
    uint32_t lba;
    int next;
    struct blockdev *d = device_and_number(argc, argv, &next, &lba);
    if (d == NULL || next != argc) {
        shell_usage(argv[0]);
        return;
    }
    uint8_t data[SECTOR_SIZE];
    if (!blockdev_read(d, lba, 1, data)) {
        shell_error("Could not read sector %u of %s\n", lba, d->name);
        return;
    }
    for (int row = 0; row < SECTOR_SIZE; row += 16) {
        kprintf("%03x: ", row);
        for (int i = 0; i < 16; i++) kprintf("%02x ", data[row + i]);
        for (int i = 0; i < 16; i++) {
            char c = data[row + i];
            kprintf("%c", (c >= ' ' && c <= '~') ? c : '.');
        }
        kprintf("\n");
    }
}

/* write [DEVICE] N TEXT: put some text at the start of a sector, and
   zeros after it. */
static void cmd_write(int argc, char **argv) {
    uint32_t lba;
    int next;
    struct blockdev *d = device_and_number(argc, argv, &next, &lba);
    if (d == NULL || next >= argc) {
        shell_usage(argv[0]);
        return;
    }
    char text[LINE_MAX];
    shell_join(argc, argv, next, text, sizeof(text));
    uint8_t data[SECTOR_SIZE] = {0};
    for (int i = 0; text[i] != '\0' && i < SECTOR_SIZE; i++) data[i] = text[i];
    if (blockdev_write_raw(d, lba, 1, data)) kprintf("Wrote sector %u of %s\n", lba, d->name);
    else shell_error("Could not write sector %u of %s\n", lba, d->name);
}

/* mount [[-w|-r] SOURCE PATH [TYPE]]: list the mounts, or mount a device (or
   tmpfs, proc or dev) at PATH. -w: to change what is on it, though it is not
   marked as inos's; -r: only to read, though it is. */
static void cmd_mount(int argc, char **argv) {
    int flags = 0;
    if (argc > 1 && argv[1][0] == '-') {
        flags = strcmp(argv[1], "-w") == 0 ? MOUNT_WRITE : strcmp(argv[1], "-r") == 0 ? MOUNT_READ_ONLY : -1;
        if (flags < 0 || argc < 4) {
            shell_usage(argv[0]);
            return;
        }
        argc--;                                 /* argv[0] is only for shell_usage */
        argv++;
    }
    if (argc == 1) {
        vfs_list_mounts();
        return;
    }
    if (argc != 3 && argc != 4) {
        shell_usage(argv[0]);
        return;
    }
    char path[PATH_MAX];
    if (!shell_path(argv[2], path)) return;
    int error = storage_mount(argv[1], path, argc == 4 ? argv[3] : NULL, flags);
    if (error == -ENODEV) shell_error("mount: no such device: %s (see disk)\n", argv[1]);
    else if (error == -EINVAL) shell_error("mount: %s holds no file system I know, or %s is not a good place\n", argv[1], path);
    else if (error == -EBUSY) shell_error("mount: %s is mounted already, or something is mounted at %s\n", argv[1], path);
    else if (error == -EROFS) shell_error("mount: INOS can only read what %s holds: leave out -w\n", argv[1]);
    else if (error) shell_error("mount: error %d\n", -error);
    else kprintf("Mounted %s at %s\n", argv[1], path);
}

static void cmd_umount(int argc, char **argv) {
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    char path[PATH_MAX];
    if (!shell_path(argv[1], path)) return;
    int error = storage_unmount(path);
    if (error == -EBUSY) shell_error("umount: %s is in use (open files, programs, or a mount inside it)\n", path);
    else if (error) shell_error("umount: nothing is mounted at %s\n", path);
    else kprintf("Unmounted %s\n", path);
}

static void cmd_sync(int argc, char **argv) {
    (void)argc; (void)argv;
    storage_sync();
}

static void cmd_cache(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "drop") == 0) {
        bcache_drop();
        kprintf("Block cache emptied.\n");
        return;
    }
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        bcache_enable(argv[1][1] == 'n');
        kprintf("Block cache %s.\n", argv[1]);
        return;
    }
    if (argc == 3 && strcmp(argv[1], "writeback") == 0 &&
        (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0)) {
        bool on = argv[2][1] == 'n';
        if (!bcache_set_write_back(on)) shell_error("cache: some changed blocks could not be written\n");
        kprintf("Writes now go %s.\n", on ? "to the cache, and to the disk within 2 seconds"
                                          : "to the disk at once (write-through)");
        return;
    }
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    struct bcache_stats s;
    bcache_get_stats(&s);
    kprintf("Block cache %s: %lu of %lu blocks used (%lu KiB each)\n", s.enabled ? "on" : "off",
            s.used, s.capacity, (uint64_t)BCACHE_BLOCK_SIZE / 1024);
    kprintf("  %lu hits, %lu misses, %lu evictions, %lu blocks read ahead\n",
            s.hits, s.misses, s.evictions, s.read_ahead);
    kprintf("  writes: %s, %lu blocks waiting, %lu written back, %lu sectors written\n",
            s.write_back ? "write-back" : "write-through", s.dirty, s.written_back, s.writes);
    kprintf("  %lu pages shown by shared mappings of files\n", s.mapped);
}

/* dma [on|off]: show or switch bus master DMA for the disks. */
static void cmd_dma(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        bool on = argv[1][1] == 'n';
        if (!ata_set_dma(on)) shell_error("dma: this disk controller cannot do DMA\n");
        else kprintf("Disk transfers now use %s.\n", on ? "DMA" : "PIO");
        return;
    }
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    struct ata_stats s;
    ata_get_stats(&s);
    kprintf("Disk transfers: %s\n", ata_dma() ? "DMA (the controller copies, IRQ 14 says when)"
                                             : "PIO (the CPU copies every word)");
    kprintf("  %lu sectors moved by DMA, %lu by PIO\n", s.dma_sectors, s.pio_sectors);
}

const struct command disk_commands[] = {
    { "disk",   "disk [fail DEV N]", "list the disks and partitions, or make N transfers fail", NEEDS_DISK, cmd_disk },
    { "mount",  "mount [[-w|-r] SRC PATH [TYPE]]", "list mounts, or mount a disk, tmpfs, proc or dev at PATH", NEEDS_NOTHING, cmd_mount },
    { "umount", "umount PATH",       "unmount the file system at PATH",          NEEDS_NOTHING, cmd_umount },
    { "sync",   "sync",              "put every change on the disks now",        NEEDS_NOTHING, cmd_sync },
    { "sector", "sector [DEV] N",    "show sector N of a disk (ata0)",           NEEDS_DISK,    cmd_sector },
    { "write",  "write [DEV] N TEXT", "put TEXT in sector N of a disk (careful!)", NEEDS_DISK,  cmd_write },
    { "cache", "cache [drop|on|off|writeback on|off]", "show, empty or switch the disk block cache", NEEDS_NOTHING, cmd_cache },
    { "dma",   "dma [on|off]",     "show or switch DMA for disk transfers", NEEDS_DISK, cmd_dma },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
