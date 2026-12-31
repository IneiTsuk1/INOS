#pragma once
#include "vfs.h"

/* /dev: files that are devices rather than data, such as:
     /dev/audio   write a WAV file to it and the sound card plays it
                  (item 53; see sound.h)
     /dev/volume  how loud everything plays, 0 to 100
   Mount it with vfs_mount("/dev", &devfs_ops, devfs_instance(), "dev"). */
void *devfs_instance(void);
extern const struct vfs_ops devfs_ops;

/* One device. Its calls may sleep. They may come from several programs at once. */
struct devfs_device {
    const char *name;
    bool (*present)(void);                       /* NULL: always there */
    int64_t (*read)(uint64_t offset, void *buffer, uint64_t length);
    int64_t (*write)(uint64_t offset, const void *buffer, uint64_t length);
    uint64_t (*size)(void);                      /* bytes to read now; NULL: 0 */
};

/* For kernel modules: add a device to /dev, which stays where it is until it
   is removed. 0, -EEXIST or -ENOSPC. devfs_remove waits until nobody is in
   one of its calls; after it, a program that has it open gets errors. */
int devfs_add(const struct devfs_device *device);
void devfs_remove(const struct devfs_device *device);

/* Is this for programs that may use sound: /dev/audio, and /dev/volume to
   `change` it? Everyone may read how loud it is. */
bool devfs_is_sound(const struct vfs_node *node, bool change);
