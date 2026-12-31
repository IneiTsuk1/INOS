#pragma once
#include <stdint.h>
#include "vfs.h"

/* tmpfs (item 46): a file system kept in RAM, such as /tmp. Fast, and
   gone at the next boot. `limit` caps the bytes its files may hold. */
void *tmpfs_new(uint64_t limit);
extern const struct vfs_ops tmpfs_ops;
