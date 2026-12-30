#pragma once
#include <stdbool.h>
#include "vfs.h"

struct blockdev;

/* Read the boot sector and check that the block device holds a FAT32
   file system. Returns the instance to mount with
   vfs_mount(path, &fat_ops, instance, ...), or NULL. Without `writable`
   nothing on it changes, not even the mark that it is in use. */
void *fat_open(struct blockdev *disk, bool writable);

/* The FAT32 driver: reads and writes, with long file names. */
extern const struct vfs_ops fat_ops;
