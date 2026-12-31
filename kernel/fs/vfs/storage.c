#include "storage.h"
#include "bcache.h"
#include "blockdev.h"
#include "cmdline.h"
#include "crypt.h"
#include "ext2.h"
#include "exfat.h"
#include "ext4.h"
#include "fat.h"
#include "fsprobe.h"
#include "mutex.h"
#include "ntfs.h"
#include "print.h"
#include "procfs.h"
#include "ramdisk.h"
#include "devfs.h"
#include "driver.h"
#include "string.h"
#include "thread.h"
#include "tmpfs.h"
#include "vfs.h"
#include "inos/abi.h"
#include "inos/errno.h"

#define TMPFS_LIMIT (16ull * 1024 * 1024)       /* /tmp holds at most 16 MiB */

bool storage_init(void) {
    driver_start(DRIVER_DISK);
    return blockdev_count() > 0;
}

/* Does a device have partitions (then it is not mounted itself)? */
static bool has_partitions(const struct blockdev *d) {
    for (int i = 0; i < blockdev_count(); i++) {
        const struct blockdev *part = blockdev_get(i);
        if (part && part->parent == d) return true;
    }
    return false;
}

/* ---- Which driver opens what ---------------------------------------------------- */

static void *open_ext_to_write(struct blockdev *d, const struct vfs_ops **ops) {
    *ops = &ext2_ops;
    return ext2_open(d);
}

static void *open_ext_to_read(struct blockdev *d, const struct vfs_ops **ops) {
    void *fs = ext4_open(d);
    if (fs) *ops = ext4_ops_of(fs);
    return fs;
}

static void *open_fat_to_write(struct blockdev *d, const struct vfs_ops **ops) {
    *ops = &fat_ops;
    return fat_open(d, true);
}

static void *open_fat_to_read(struct blockdev *d, const struct vfs_ops **ops) {
    *ops = &fat_ops;
    return fat_open(d, false);
}

static void *open_exfat_to_write(struct blockdev *d, const struct vfs_ops **ops) {
    *ops = &exfat_ops;
    return exfat_open(d, true);
}

static void *open_exfat_to_read(struct blockdev *d, const struct vfs_ops **ops) {
    *ops = &exfat_ops;
    return exfat_open(d, false);
}

static void *open_ntfs(struct blockdev *d, const struct vfs_ops **ops) {
    *ops = &ntfs_ops;
    return ntfs_open(d);
}

struct fs_driver {
    const char *type;                                       /* what fs_identify calls it */
    void *(*open_to_read)(struct blockdev *, const struct vfs_ops **);
    void *(*open_to_write)(struct blockdev *, const struct vfs_ops **);     /* NULL: we cannot */
};

static const struct fs_driver drivers[] = {
    { "ext2",  open_ext_to_read,   open_ext_to_write },
    { "ext3",  open_ext_to_read,   open_ext_to_write },
    { "ext4",  open_ext_to_read,   NULL },
    { "fat32", open_fat_to_read,   open_fat_to_write },
    { "exfat", open_exfat_to_read, open_exfat_to_write },
    { "ntfs",  open_ntfs,          NULL },
};

/* Has the caller of mount named the type `type` (NULL: any)? "ext2" and "fat"
   are what people have always written for the whole family. */
static bool type_fits(const char *type, const char *found) {
    if (type == NULL || strcmp(type, "auto") == 0 || strcmp(type, found) == 0) return true;
    return (strcmp(type, "ext2") == 0 && strncmp(found, "ext", 3) == 0) ||
           (strcmp(type, "fat") == 0 && strcmp(found, "fat32") == 0);
}

/* Look at what a device holds, and note it for /proc/volumes. */
static bool identify(struct blockdev *d, struct fs_identity *id) {
    bool known = !has_partitions(d) && fs_identify(d, id);
    if (!known) memset(id, 0, sizeof(*id));
    memcpy(d->holds, id->type, sizeof(d->holds));
    d->ours = id->mark != MARK_NONE;
    return known;
}

/* Open what `d` holds. Whether for writing: if `flags` say so (MOUNT_WRITE,
   MOUNT_READ_ONLY), else only what is marked as ours. Before that is decided
   nothing can write to it, and what is opened to read never can be. */
static int open_device(struct blockdev *d, const char *type, int flags, const struct vfs_ops **ops, void **fs,
                       int *vfs_flags) {
    struct fs_identity id;
    if (!identify(d, &id) || !type_fits(type, id.type)) return -EINVAL;
    const struct fs_driver *driver = NULL;
    for (size_t i = 0; i < sizeof(drivers) / sizeof(drivers[0]); i++) {
        if (strcmp(drivers[i].type, id.type) == 0) driver = &drivers[i];
    }
    if (driver == NULL) return -EINVAL;
    bool write = (flags & MOUNT_WRITE) || (id.mark == MARK_DATA && !(flags & MOUNT_READ_ONLY));
    if (write && driver->open_to_write == NULL) {
        if (flags & MOUNT_WRITE) return -EROFS;
        write = false;
    }
    d->may_write = write;
    *fs = write ? driver->open_to_write(d, ops) : driver->open_to_read(d, ops);
    if (*fs == NULL) {
        d->may_write = false;
        return -EINVAL;
    }
    /* Whoever made the disk can have put programs on it that say they are root's. */
    uint64_t offset;
    *vfs_flags = (write ? 0 : VFS_READ_ONLY) |
                 (!d->ours || blockdev_disk(d, &offset)->removable ? VFS_NO_SET_IDS : 0);
    return 0;
}

/* Is a device mounted already? */
struct source_search { const char *name; bool found; };

static void match_source(const char *path, const char *type, const char *source, int users,
                         bool read_only, void *context) {
    (void)path; (void)type; (void)users; (void)read_only;
    struct source_search *s = context;
    if (strcmp(s->name, source) == 0) s->found = true;
}

static bool is_mounted(const char *source) {
    struct source_search s = { source, false };
    vfs_each_mount(match_source, &s);
    return s.found;
}

static struct mutex mounting;       /* so that two cannot open the same disk at once */

static int mount_one(const char *source, const char *path, const char *type, int flags) {
    const struct vfs_ops *ops = NULL;
    struct blockdev *d = NULL;
    void *fs = NULL;
    int vfs_flags = 0;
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
        d = blockdev_find(source);
        if (d == NULL) return -ENODEV;
        if (is_mounted(source)) return -EBUSY;      /* two drivers on one disk would fight */
        int error = open_device(d, type, flags, &ops, &fs, &vfs_flags);
        if (error) return error;
        /* INOS's own programs are on it, su among them. */
        if (strcmp(path, "/") == 0) vfs_flags &= ~VFS_NO_SET_IDS;
    }
    if (flags & MOUNT_READ_ONLY) vfs_flags |= VFS_READ_ONLY;
    int error = vfs_mount(path, ops, fs, source, vfs_flags);
    if (error) {
        if (ops->unmount) ops->unmount(fs);
        if (d) d->may_write = false;
    }
    return error;
}

int storage_mount(const char *source, const char *path, const char *type, int flags) {
    mutex_lock(&mounting);
    int error = mount_one(source, path, type, flags);
    mutex_unlock(&mounting);
    return error;
}

int storage_unmount(const char *path) {
    mutex_lock(&mounting);
    int error = vfs_unmount(path);
    /* Whatever that was: what is not mounted, nobody has open for writing. */
    for (int i = 0; error == 0 && i < blockdev_count(); i++) {
        struct blockdev *d = blockdev_get(i);
        if (d && d->may_write && !is_mounted(d->name)) d->may_write = false;
    }
    mutex_unlock(&mounting);
    return error;
}

/* ---- Who has a disk -------------------------------------------------------------- */

/* Is it mounted or open itself? */
static bool is_held(const struct blockdev *d) {
    if (is_mounted(d->name)) return true;
    for (int i = 0; i < blockdev_count(); i++) {
        const struct blockdev *other = blockdev_get(i);
        if (other && crypt_under(other) == d) return true;
    }
    return false;
}

/* Is a device in use: mounted, or open as an encrypted disk, itself, a partition of it
   or the disk that it is a part of? Then nobody else may write to it. */
static bool storage_in_use(struct blockdev *d) {
    if (is_held(d) || (d->parent && is_held(d->parent))) return true;
    for (int i = 0; i < blockdev_count(); i++) {
        const struct blockdev *part = blockdev_get(i);
        if (part && part->parent == d && is_held(part)) return true;
    }
    return false;
}

static int raw_check(const char *source, uint64_t lba, uint32_t count, struct blockdev **out) {
    struct blockdev *d = blockdev_find(source);
    if (d == NULL) return -ENODEV;
    if (count == 0 || lba >= d->sectors || count > d->sectors - lba) return -EINVAL;
    *out = d;
    return 0;
}

int storage_raw_read(const char *source, uint64_t lba, uint32_t count, void *buffer) {
    struct blockdev *d;
    int error = raw_check(source, lba, count, &d);
    return error ? error : blockdev_read(d, lba, count, buffer) ? 0 : -EIO;
}

int storage_raw_write(const char *source, uint64_t lba, uint32_t count, const void *buffer) {
    struct blockdev *d;
    mutex_lock(&mounting);                      /* so that nobody mounts it meanwhile */
    int error = raw_check(source, lba, count, &d);
    uint64_t offset;
    if (!error && storage_in_use(d)) error = -EBUSY;
    if (!error && blockdev_disk(d, &offset)->read_only) error = -EROFS;
    if (!error && !blockdev_write_raw(d, lba, count, buffer)) error = -EIO;
    mutex_unlock(&mounting);
    return error;
}

int storage_crypt_open(const char *source, const struct crypt_setup *setup, char name[12]) {
    struct blockdev *d, *opened = NULL;
    struct fs_identity id;
    mutex_lock(&mounting);
    d = blockdev_find(source);
    int error = d == NULL ? -ENODEV : storage_in_use(d) ? -EBUSY : 0;
    if (!error) {
        identify(d, &id);                       /* it may be new: /proc/volumes */
        error = crypt_open(d, setup, &opened);
        if (!error) memcpy(name, opened->name, sizeof(opened->name));
    }
    mutex_unlock(&mounting);
    if (!error) storage_disk_added(opened);
    return error;
}

int storage_crypt_close(const char *name) {
    mutex_lock(&mounting);
    struct blockdev *d = blockdev_find(name);
    int error = d == NULL || crypt_under(d) == NULL ? -EINVAL : storage_in_use(d) ? -EBUSY : 0;
    if (!error) crypt_close(d);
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
static bool mount_device(struct blockdev *d, const char *path, int flags) {
    if (storage_mount(d->name, path, NULL, flags) != 0) return false;
    kprintf("VFS: mounted %s at %s%s\n", d->name, path,
            d->may_write ? "" : d->ours ? ", read-only" : ", read-only: it is not marked as inos's");
    return true;
}

static bool booted;                 /* storage_mount_boot is done */

/* Start from `d`? `asked`: the disk that root= names, marked or not. */
static bool mount_root(struct blockdev *d, const char *asked) {
    struct fs_identity id;
    if (has_partitions(d) || !identify(d, &id)) return false;
    if (asked[0] ? strcmp(d->name, asked) != 0 : id.mark != MARK_ROOT) return false;
    return mount_device(d, "/", MOUNT_WRITE);
}

/* The root: the disk marked inos-root, on ata0 if there are several, or the one
   that root=NAME on the kernel's command line says. Any other ext2 disk
   belongs to some other system. */
static struct blockdev *find_root(const char *asked) {
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < blockdev_count(); i++) {
            struct blockdev *d = blockdev_get(i);
            uint64_t offset;
            if (d == NULL || (pass == 0 && strcmp(blockdev_disk(d, &offset)->name, "ata0") != 0)) continue;
            if (mount_root(d, asked)) return d;
        }
    }
    return NULL;
}

#define ROOT_WAIT_MS 5000
#define ROOT_LOOK_MS 100

/* The same, for a disk that needs some time, and then the copy in memory. */
static struct blockdev *wait_for_root(const char *asked, bool (*look_again)(void)) {
    bool from_memory = strcmp(asked, "ram0") == 0;
    struct blockdev *root = from_memory ? NULL : find_root(asked);
    int seen = blockdev_count();
    for (int ms = 0; root == NULL && !from_memory && ms < ROOT_WAIT_MS && look_again(); ms += ROOT_LOOK_MS) {
        if (ms == 0) kprintf("VFS: waiting for the disk to start from\n");
        thread_sleep(ROOT_LOOK_MS);
        if (blockdev_count() != seen) root = find_root(asked);
        seen = blockdev_count();
    }
    if (root) {
        ramdisk_discard();
    } else if (ramdisk_add() && (root = find_root("ram0")) != NULL) {
        if (!from_memory) kprintf_error("VFS: no disk to start from: starting from the copy in memory\n");
        kprintf("VFS: what is changed in / is lost when the machine is switched off\n");
    }
    return root;
}

bool storage_mount_boot(bool (*look_again)(void)) {
    char asked[sizeof(((struct blockdev *)0)->name)];
    cmdline_value("root", asked, sizeof(asked));
    struct blockdev *root = wait_for_root(asked, look_again);
    bool have_files = root != NULL;
    if (root == NULL && asked[0]) {
        kprintf_error("VFS: cannot start from %s, which root= names: it is no ext2 or ext3 disk\n", asked);
    } else if (root == NULL) {
        kprintf_error("VFS: no disk is marked as inos's (an ext2 or ext3 file system with the label inos-root).\n"
                      "VFS: To start from another one all the same, add root=NAME to the kernel's command line.\n");
    }

    /* Every other file system: the first FAT32 that is ours at /fat (as
       before), the rest at /mnt/NAME. What is not ours can only be read. */
    bool fat_done = false;
    for (int i = 0; i < blockdev_count(); i++) {
        struct blockdev *d = blockdev_get(i);
        struct fs_identity id;
        if (d == NULL || d == root || !identify(d, &id)) continue;
        char path[PLACE_MAX];
        if (!fat_done && id.mark == MARK_DATA && strcmp(id.type, "fat32") == 0) {
            memcpy(path, "/fat", 5);
            fat_done = true;
        } else {
            place_for(d, path);
        }
        if (mount_device(d, path, 0)) have_files = true;
    }

    if (have_files) {
        static const char *const special[][2] = { { "tmpfs", "/tmp" }, { "proc", "/proc" }, { "dev", "/dev" } };
        for (size_t i = 0; i < sizeof(special) / sizeof(special[0]); i++) {
            int error = storage_mount(special[i][0], special[i][1], special[i][0], 0);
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
        struct fs_identity id;
        if (d == NULL || (d != disk && d->parent != disk) || !identify(d, &id)) continue;
        char path[PLACE_MAX];
        place_for(d, path);
        mount_device(d, path, 0);
    }
}

/* An open encrypted disk that lies on `disk`, or NULL. */
static struct blockdev *crypt_on(const struct blockdev *disk) {
    for (int i = 0; i < blockdev_count(); i++) {
        struct blockdev *d = blockdev_get(i), *under = d ? crypt_under(d) : NULL;
        if (under && (under == disk || under->parent == disk)) return d;
    }
    return NULL;
}

/* Take away what is mounted from a disk that is gone. False if one is "/". */
static bool unmount_lost(const struct blockdev *disk) {
    bool is_root = false;
    for (int i = 0; i < blockdev_count(); i++) {
        struct blockdev *d = blockdev_get(i);
        if (d == NULL || (d != disk && d->parent != disk)) continue;
        if (vfs_unmount_lost(d->name) == -EBUSY) is_root = true;
    }
    return !is_root;
}

bool storage_disk_removed(struct blockdev *disk) {
    __atomic_store_n(&disk->gone, true, __ATOMIC_SEQ_CST);  /* who waits for it gives up, and lets us in */
    mutex_lock(&mounting);
    for (struct blockdev *d; (d = crypt_on(disk)) != NULL; ) {
        __atomic_store_n(&d->gone, true, __ATOMIC_SEQ_CST);
        unmount_lost(d);                                    /* (INOS does not start from those) */
        crypt_close(d);
    }
    bool is_root = !unmount_lost(disk);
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
