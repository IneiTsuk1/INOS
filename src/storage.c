#include "storage.h"
#include "ata.h"
#include "ahci.h"
#include "nvme.h"
#include "virtio_blk.h"
#include "bcache.h"
#include "blockdev.h"
#include "ext2.h"
#include "fat.h"
#include "mutex.h"
#include "print.h"
#include "procfs.h"
#include "devfs.h"
#include "string.h"
#include "tmpfs.h"
#include "vfs.h"
#include "inos/errno.h"

#define TMPFS_LIMIT (16ull * 1024 * 1024)       /* /tmp holds at most 16 MiB */

int storage_init(void) {
    int disks = ata_init();
    ata_register();                             /* "ata0", "ata1", and partitions */
    disks += virtio_blk_init();                 /* "vda", ...  */
    disks += ahci_init();                       /* "sda", ...  */
    disks += nvme_init();                       /* "nvme0", ... */
    return disks;
}

/* Does a device have partitions (then it is not mounted itself)? */
static bool has_partitions(const struct blockdev *d) {
    for (int i = 0; i < blockdev_count(); i++) {
        const struct blockdev *part = blockdev_get(i);
        if (part && part->parent == d) return true;
    }
    return false;
}

/* Open whatever file system `d` holds: its instance and driver. */
static void *open_any(struct blockdev *d, const struct vfs_ops **ops, const char *type) {
    bool any = type == NULL || strcmp(type, "auto") == 0;
    void *fs = NULL;
    if ((any || strcmp(type, "ext2") == 0) && (fs = ext2_open(d)) != NULL) {
        *ops = &ext2_ops;
        return fs;
    }
    if ((any || strcmp(type, "fat32") == 0 || strcmp(type, "fat") == 0) &&
        (fs = fat_open(d)) != NULL) {
        *ops = &fat_ops;
        return fs;
    }
    return NULL;
}

/* Is a device mounted already? */
struct source_search { const char *name; bool found; };

static void match_source(const char *path, const char *type, const char *source, int users,
                         void *context) {
    (void)path; (void)type; (void)users;
    struct source_search *s = context;
    if (strcmp(s->name, source) == 0) s->found = true;
}

static bool is_mounted(const char *source) {
    struct source_search s = { source, false };
    vfs_each_mount(match_source, &s);
    return s.found;
}

/* Anyone can plug a stick in, with programs on it that say they are root's. */
static int mount_flags(struct blockdev *d) {
    uint64_t offset;
    return blockdev_disk(d, &offset)->removable ? VFS_NO_SET_IDS : 0;
}

static struct mutex mounting;       /* so that two cannot open the same disk at once */

static int mount_one(const char *source, const char *path, const char *type) {
    const struct vfs_ops *ops = NULL;
    void *fs = NULL;
    int flags = 0;
    if (strcmp(source, "tmpfs") == 0 || (type && strcmp(type, "tmpfs") == 0)) {
        fs = tmpfs_new(TMPFS_LIMIT);
        ops = &tmpfs_ops;
        if (fs == NULL) return -ENOMEM;
    } else if (strcmp(source, "proc") == 0 || (type && strcmp(type, "proc") == 0)) {
        fs = procfs_instance();
        ops = &procfs_ops;
    } else if (strcmp(source, "dev") == 0 || (type && strcmp(type, "dev") == 0)) {
        fs = devfs_instance();
        ops = &devfs_ops;
    } else {
        struct blockdev *d = blockdev_find(source);
        if (d == NULL) return -ENODEV;
        if (is_mounted(source)) return -EBUSY;      /* two drivers on one disk would fight */
        fs = open_any(d, &ops, type);
        if (fs == NULL) return -EINVAL;
        flags = mount_flags(d);
    }
    int error = vfs_mount(path, ops, fs, source, flags);
    if (error && ops->unmount) ops->unmount(fs);
    return error;
}

int storage_mount(const char *source, const char *path, const char *type) {
    mutex_lock(&mounting);
    int error = mount_one(source, path, type);
    mutex_unlock(&mounting);
    return error;
}

/* "/mnt/NAME", where a disk goes by itself. */
#define PLACE_MAX 32
static void place_for(const struct blockdev *d, char place[PLACE_MAX]) {
    memcpy(place, "/mnt/", 5);
    size_t n = strlen(d->name);
    if (n > PLACE_MAX - 6) n = PLACE_MAX - 6;
    memcpy(place + 5, d->name, n);
    place[5 + n] = '\0';
}

/* Mount `d` at `path`, saying so. */
static bool mount_device(struct blockdev *d, const char *path, const char *type) {
    int error = storage_mount(d->name, path, type);
    if (error == 0) {
        kprintf("VFS: mounted %s at %s\n", d->name, path);
        return true;
    }
    return false;
}

static bool booted;                 /* storage_mount_boot is done */

bool storage_mount_boot(void) {
    bool have_files = false;
    /* The root: ext2 on ata0 (or one of its partitions), else the first
       ext2 anywhere. */
    struct blockdev *root = NULL;
    for (int pass = 0; pass < 2 && root == NULL; pass++) {
        for (int i = 0; i < blockdev_count() && root == NULL; i++) {
            struct blockdev *d = blockdev_get(i);
            if (d == NULL) continue;
            uint64_t offset;
            struct blockdev *disk = blockdev_disk(d, &offset);
            if (pass == 0 && strcmp(disk->name, "ata0") != 0) continue;
            if (has_partitions(d)) continue;
            if (mount_device(d, "/", "ext2")) root = d;
        }
    }
    have_files = root != NULL;

    /* Every other file system: the first FAT32 at /fat (as before), the
       rest at /mnt/NAME. */
    bool fat_done = false;
    for (int i = 0; i < blockdev_count(); i++) {
        struct blockdev *d = blockdev_get(i);
        if (d == NULL || d == root || has_partitions(d) || is_mounted(d->name)) continue;
        const struct vfs_ops *ops;
        void *fs = open_any(d, &ops, NULL);
        if (fs == NULL) continue;
        char path[PLACE_MAX];
        if (!fat_done && ops == &fat_ops) {
            memcpy(path, "/fat", 5);
            fat_done = true;
        } else {
            place_for(d, path);
        }
        if (vfs_mount(path, ops, fs, d->name, mount_flags(d)) == 0) {
            kprintf("VFS: mounted %s (%s) at %s\n", d->name, ops->type, path);
            have_files = true;
        } else if (ops->unmount) {
            ops->unmount(fs);
        }
    }

    if (have_files) {
        static const char *const special[][2] = { { "tmpfs", "/tmp" }, { "proc", "/proc" }, { "dev", "/dev" } };
        for (size_t i = 0; i < sizeof(special) / sizeof(special[0]); i++) {
            int error = storage_mount(special[i][0], special[i][1], special[i][0]);
            if (error == 0) kprintf("VFS: %s at %s\n", special[i][0], special[i][1]);
            else kprintf("VFS: could not mount %s at %s (error %d)\n", special[i][0], special[i][1], error);
        }
    }
    bcache_start_flusher();
    booted = true;
    return have_files;
}

/* ---- Disks that come and go ---------------------------------------------------- */

void storage_disk_added(struct blockdev *disk) {
    if (!booted) return;
    for (int i = 0; i < blockdev_count(); i++) {
        struct blockdev *d = blockdev_get(i);
        if (d == NULL || (d != disk && d->parent != disk) || has_partitions(d)) continue;
        char path[PLACE_MAX];
        place_for(d, path);
        mount_device(d, path, NULL);
    }
}

bool storage_disk_removed(struct blockdev *disk) {
    __atomic_store_n(&disk->gone, true, __ATOMIC_SEQ_CST);  /* who waits for it gives up, and lets us in */
    bool is_root = false;
    mutex_lock(&mounting);
    for (int i = 0; i < blockdev_count(); i++) {
        struct blockdev *d = blockdev_get(i);
        if (d == NULL || (d != disk && d->parent != disk)) continue;
        if (vfs_unmount_lost(d->name) == -EBUSY) is_root = true;
    }
    if (is_root) kprintf_error("storage: %s is gone, and INOS runs from it\n", disk->name);
    else blockdev_remove(disk);
    mutex_unlock(&mounting);
    return !is_root;
}

void storage_disk_lost(struct blockdev *disk) {
    if (disk->requests == NULL) return;                     /* it never was one of our disks */
    __atomic_store_n(&disk->gone, true, __ATOMIC_SEQ_CST);  /* no new requests, and nobody tries again */
    if (disk->ops->give_up) disk->ops->give_up(disk);
    if (storage_disk_removed(disk)) kprintf_error("storage: going on without %s\n", disk->name);
}

void storage_sync(void) {
    vfs_sync();
    bcache_flush_all();
    for (int i = 0; i < blockdev_count(); i++) {
        struct blockdev *d = blockdev_get(i);
        if (d && d->parent == NULL) blockdev_flush(d);
    }
}
