#pragma once
#include "vfs.h"

/* /proc (item 47): files that show the kernel's state as text, made
   fresh each time they are read. Mount it with
   vfs_mount("/proc", &procfs_ops, procfs_instance(), "proc"). */
void *procfs_instance(void);
extern const struct vfs_ops procfs_ops;
