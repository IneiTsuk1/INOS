#include "devfs.h"
#include "lock.h"
#include "sound.h"
#include "string.h"
#include "thread.h"
#include "inos/errno.h"

/* Node ids: 1 is /dev, then one per device below, then those that modules
   added. No id is used twice: a file that is still open after its device
   went must not become another device. */
#define ROOT_ID 1

/* /dev/null: reads nothing, swallows writes. /dev/zero: reads zeros. */
static int64_t null_read(uint64_t offset, void *buffer, uint64_t length) {
    (void)offset, (void)buffer, (void)length;
    return 0;
}

static int64_t null_write(uint64_t offset, const void *buffer, uint64_t length) {
    (void)offset, (void)buffer;
    return (int64_t)length;
}

static int64_t zero_read(uint64_t offset, void *buffer, uint64_t length) {
    (void)offset;
    memset(buffer, 0, length);
    return (int64_t)length;
}

/* vfs_read gives nothing after a file's end: the text must count. */
static uint64_t volume_size(void) {
    char text[8];
    return (uint64_t)sound_volume_read(0, text, sizeof(text));
}

static const struct devfs_device devices[] = {
    { "audio", sound_present, NULL, sound_write, NULL },
    { "volume", sound_present, sound_volume_read, sound_volume_write, volume_size },
    { "null", NULL, null_read, null_write, NULL },
    { "zero", NULL, zero_read, null_write, NULL },
};
#define DEVICE_COUNT (sizeof(devices) / sizeof(devices[0]))

static int dev_dummy;                            /* the instance: no state */

void *devfs_instance(void) {
    return &dev_dummy;
}

static void make_node(const char *name, uint64_t id, bool directory, struct vfs_node *out) {
    memset(out, 0, sizeof(*out));
    size_t n = strlen(name);
    if (n >= VFS_NAME_MAX) n = VFS_NAME_MAX - 1;
    memcpy(out->name, name, n);
    out->is_directory = directory;
    out->mode = directory ? VFS_MODE_DIRECTORY | 0555 : VFS_MODE_FILE | 0666;
    out->links = directory ? 2 : 1;
    out->id = id;
    out->ops = &devfs_ops;
    out->fs = &dev_dummy;
}

static bool there(const struct devfs_device *d) {
    return d->present == NULL || d->present();
}

/* The devices that modules added. The lock guards the table; `users` keeps
   a device, and so its module's code, while one of its calls runs. */
#define ADDED_MAX 16
static struct added {
    const struct devfs_device *device;           /* NULL: free */
    uint64_t id;
    int users;
} added[ADDED_MAX];
static uint64_t next_id = 2 + DEVICE_COUNT;
static struct lock added_lock;
LOCK_STATS(added, &added_lock, "devfs");

/* A device in use, until device_put. */
struct used {
    const struct devfs_device *device;
    struct added *added;                         /* NULL: one of devices[] */
    uint64_t id;
};

static bool device_get(uint64_t id, struct used *out) {
    if (id < 2) return false;
    *out = (struct used){ NULL, NULL, id };
    if (id - 2 < DEVICE_COUNT) {
        out->device = &devices[id - 2];
        return true;
    }
    lock_acquire(&added_lock);
    for (int i = 0; i < ADDED_MAX && out->device == NULL; i++) {
        if (added[i].device == NULL || added[i].id != id) continue;
        added[i].users++;
        *out = (struct used){ added[i].device, &added[i], id };
    }
    lock_release(&added_lock);
    return out->device != NULL;
}

static void device_put(const struct used *d) {
    if (d->added == NULL) return;
    lock_acquire(&added_lock);
    d->added->users--;
    lock_release(&added_lock);
}

/* The first device with an id from `id` on that is there: for going through all. */
static bool device_from(uint64_t id, struct used *out) {
    for (;; id++) {
        lock_acquire(&added_lock);
        uint64_t end = next_id;
        lock_release(&added_lock);
        if (id >= end) return false;
        if (!device_get(id, out)) continue;
        if (there(out->device)) return true;
        device_put(out);
    }
}

int devfs_add(const struct devfs_device *device) {
    for (size_t i = 0; i < DEVICE_COUNT; i++) {
        if (strcmp(devices[i].name, device->name) == 0) return -EEXIST;
    }
    int error = -ENOSPC;
    struct added *place = NULL;
    lock_acquire(&added_lock);
    for (int i = 0; i < ADDED_MAX; i++) {
        struct added *a = &added[i];
        if (a->device && strcmp(a->device->name, device->name) == 0) error = -EEXIST;
        if (a->device == NULL && a->users == 0 && place == NULL) place = a;
    }
    if (place && error != -EEXIST) {
        *place = (struct added){ device, next_id++, 0 };
        error = 0;
    }
    lock_release(&added_lock);
    return error;
}

void devfs_remove(const struct devfs_device *device) {
    struct added *place = NULL;
    lock_acquire(&added_lock);
    for (int i = 0; i < ADDED_MAX; i++) {
        if (added[i].device == device) place = &added[i];
    }
    if (place) place->device = NULL;             /* nobody finds it from now on */
    lock_release(&added_lock);
    while (place) {
        lock_acquire(&added_lock);
        bool free = place->users == 0;
        lock_release(&added_lock);
        if (free) break;
        thread_sleep(1);
    }
}

static void device_node(const struct used *d, struct vfs_node *out) {
    make_node(d->device->name, d->id, false, out);
    if (d->device->size) out->size = d->device->size();
}

bool devfs_is_sound(const struct vfs_node *node, bool change) {
    if (node->ops != &devfs_ops || node->id < 2 || node->id - 2 >= DEVICE_COUNT) return false;
    const struct devfs_device *d = &devices[node->id - 2];
    return d->write == sound_write || (change && d->write == sound_volume_write);
}

static void devfs_root(void *instance, struct vfs_node *out) {
    (void)instance;
    make_node("/", ROOT_ID, true, out);
}

static bool devfs_lookup(const struct vfs_node *dir, const char *name, size_t length,
                         struct vfs_node *out) {
    if (dir->id != ROOT_ID) return false;
    struct used d;
    for (uint64_t id = 2; device_from(id, &d); id = d.id + 1) {
        bool found = strlen(d.device->name) == length && memcmp(d.device->name, name, length) == 0;
        if (found) device_node(&d, out);
        device_put(&d);
        if (found) return true;
    }
    return false;
}

static void devfs_list(const struct vfs_node *dir, vfs_visit visit, void *context) {
    if (dir->id != ROOT_ID) return;
    struct vfs_node node;
    struct used d;
    for (uint64_t id = 2; device_from(id, &d); id = d.id + 1) {
        device_node(&d, &node);
        device_put(&d);
        if (!visit(&node, context)) return;
    }
}

static int64_t devfs_read(const struct vfs_node *file, uint64_t offset, void *buffer, uint64_t length) {
    struct used d;
    if (!device_get(file->id, &d)) return -1;
    int64_t n = d.device->read ? d.device->read(offset, buffer, length) : 0;    /* nothing to read: at the end */
    device_put(&d);
    return n;
}

static int64_t devfs_write(struct vfs_node *file, uint64_t offset, const void *buffer, uint64_t length) {
    struct used d;
    if (!device_get(file->id, &d)) return -1;
    if (offset == VFS_APPEND) offset = 0;                       /* the size stays 0 */
    int64_t n = d.device->write ? d.device->write(offset, buffer, length) : -1;
    device_put(&d);
    return n;
}

/* Opening for writing empties a file first: a device has nothing to empty. */
static bool devfs_truncate(struct vfs_node *file) {
    struct used d;
    if (!device_get(file->id, &d)) return false;
    device_put(&d);
    return true;
}

/* Lookups and listings share the mount. A write takes it alone, as on
   every file system, and a write to /dev/audio can wait while the sound
   plays (a fraction of a second per write): mount and umount wait for it. */
const struct vfs_ops devfs_ops = {
    .type     = "dev",
    .root     = devfs_root,
    .lookup   = devfs_lookup,
    .list     = devfs_list,
    .read     = devfs_read,
    .write    = devfs_write,
    .truncate = devfs_truncate,
    .shared_reads = true,
};
