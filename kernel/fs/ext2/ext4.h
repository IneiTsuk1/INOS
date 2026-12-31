#pragma once
#include <stdbool.h>
#include "vfs.h"

struct blockdev;

/* A reader for ext4, and for ext2 and ext3 disks that are not ours: it has no
   code that writes, so looking at another Linux's disk leaves every byte of it
   as it was. ext2.c, which writes, replays the journal and counts the mounts.

   After a crash the newest changes are in the journal alone. They are not put
   where they belong; instead this driver remembers which blocks the journal has
   a newer copy of, and reads those from there.

   Returns the instance to mount with vfs_mount(path, ext4_ops_of(instance), ...),
   or NULL. */
void *ext4_open(struct blockdev *disk);

/* The driver, under the name of what the disk holds: ext2, ext3 or ext4. */
const struct vfs_ops *ext4_ops_of(const void *instance);
