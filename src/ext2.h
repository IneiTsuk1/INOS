#pragma once
#include <stdbool.h>
#include "vfs.h"

/* Read the superblock and check that ATA drive `disk` holds an ext2 file
   system that this driver understands. */
bool ext2_init(int disk);

/* The ext2 driver, ready to be mounted with vfs_mount. */
extern const struct vfs_ops ext2_ops;
