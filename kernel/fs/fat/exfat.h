#pragma once
#include <stdbool.h>
#include "vfs.h"

struct blockdev;

/* exFAT, which big USB sticks and memory cards come with. Reads and writes, with
   names in any language. Without `writable` nothing on the disk changes.

   Returns the instance to mount with vfs_mount(path, &exfat_ops, instance, ...),
   or NULL. */
void *exfat_open(struct blockdev *disk, bool writable);

extern const struct vfs_ops exfat_ops;
