#pragma once
#include <stdbool.h>
#include "vfs.h"

struct blockdev;

/* Windows' file system, to read only: there is no code here that writes.
   It reads files of any size, sparse and compressed ones, and names in any
   language. What it cannot give is an error, never wrong data: encrypted files,
   and those that Windows keeps somewhere else (reparse points, such as files
   that are only in OneDrive, or packed by "CompactOS").

   Returns the instance to mount with vfs_mount(path, &ntfs_ops, instance, ...),
   or NULL. */
void *ntfs_open(struct blockdev *disk);

extern const struct vfs_ops ntfs_ops;
