#pragma once
#include <stdbool.h>
#include "vfs.h"

/* Read the boot sector and check that ATA drive `disk` holds a FAT32
   file system. */
bool fat_init(int disk);

/* The FAT32 driver, ready to be mounted with vfs_mount. Read-only. */
extern const struct vfs_ops fat_ops;
