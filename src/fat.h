#pragma once
#include <stdbool.h>
#include "vfs.h"

struct blockdev;

/* Read the boot sector and check that the block device holds a FAT32
   file system. Returns the instance to mount with
   vfs_mount(path, &fat_ops, instance, ...), or NULL. */
void *fat_open(struct blockdev *disk);

/* The FAT32 driver: reads and writes, with long file names. */
extern const struct vfs_ops fat_ops;
