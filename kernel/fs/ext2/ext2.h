#pragma once
#include <stdbool.h>
#include "vfs.h"

struct blockdev;

/* Read the superblock and check that the block device holds an ext2 file
   system that this driver understands. Returns the instance to mount
   with vfs_mount(path, &ext2_ops, instance, ...), or NULL. */
void *ext2_open(struct blockdev *disk);

/* The ext2 driver, ready to be mounted with vfs_mount. */
extern const struct vfs_ops ext2_ops;
