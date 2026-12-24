#pragma once
#include "vfs.h"

/* /dev: files that are devices rather than data. So far one:
     /dev/audio   write a WAV file to it and the sound card plays it
                  (item 53; see sound.h)
   Mount it with vfs_mount("/dev", &devfs_ops, devfs_instance(), "dev"). */
void *devfs_instance(void);
extern const struct vfs_ops devfs_ops;

/* Is this /dev/audio? */
bool devfs_is_audio(const struct vfs_node *node);
