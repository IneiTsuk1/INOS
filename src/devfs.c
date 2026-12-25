#include "devfs.h"
#include "sound.h"
#include "string.h"

/* Node ids: 1 is /dev, then one per device below. */
#define ROOT_ID 1

struct device {
    const char *name;
    bool (*present)(void);                       /* NULL: always there */
    int64_t (*read)(uint64_t offset, void *buffer, uint64_t length);
    int64_t (*write)(uint64_t offset, const void *buffer, uint64_t length);
    uint64_t (*size)(void);                      /* bytes to read now; NULL: 0 */
};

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

static const struct device devices[] = {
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

static void device_node(size_t i, struct vfs_node *out) {
    make_node(devices[i].name, 2 + i, false, out);
    if (devices[i].size) out->size = devices[i].size();
}

static const struct device *device_of(const struct vfs_node *node) {
    if (node->id < 2 || node->id - 2 >= DEVICE_COUNT) return NULL;
    return &devices[node->id - 2];
}

bool devfs_is_sound(const struct vfs_node *node, bool change) {
    const struct device *d = node->ops == &devfs_ops ? device_of(node) : NULL;
    return d != NULL && (d->write == sound_write || (change && d->write == sound_volume_write));
}

static bool there(const struct device *d) {
    return d->present == NULL || d->present();
}

static void devfs_root(void *instance, struct vfs_node *out) {
    (void)instance;
    make_node("/", ROOT_ID, true, out);
}

static bool devfs_lookup(const struct vfs_node *dir, const char *name, size_t length,
                         struct vfs_node *out) {
    if (dir->id != ROOT_ID) return false;
    for (size_t i = 0; i < DEVICE_COUNT; i++) {
        if (there(&devices[i]) && strlen(devices[i].name) == length &&
            memcmp(devices[i].name, name, length) == 0) {
            device_node(i, out);
            return true;
        }
    }
    return false;
}

static void devfs_list(const struct vfs_node *dir, vfs_visit visit, void *context) {
    if (dir->id != ROOT_ID) return;
    struct vfs_node node;
    for (size_t i = 0; i < DEVICE_COUNT; i++) {
        if (!there(&devices[i])) continue;
        device_node(i, &node);
        if (!visit(&node, context)) return;
    }
}

static int64_t devfs_read(const struct vfs_node *file, uint64_t offset, void *buffer, uint64_t length) {
    const struct device *d = device_of(file);
    if (d == NULL) return -1;
    return d->read ? d->read(offset, buffer, length) : 0;      /* nothing to read: at the end */
}

static int64_t devfs_write(struct vfs_node *file, uint64_t offset, const void *buffer, uint64_t length) {
    const struct device *d = device_of(file);
    if (d == NULL || d->write == NULL) return -1;
    if (offset == VFS_APPEND) offset = 0;                       /* the size stays 0 */
    return d->write(offset, buffer, length);
}

/* Opening for writing empties a file first: a device has nothing to empty. */
static bool devfs_truncate(struct vfs_node *file) {
    return device_of(file) != NULL;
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
