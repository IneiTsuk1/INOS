#pragma once
#include "vfs.h"

/* /dev: files that are devices rather than data, such as:
     /dev/audio   write a WAV file to it and the sound card plays it
                  (item 53; see sound.h)
     /dev/volume  how loud everything plays, 0 to 100
   Mount it with vfs_mount("/dev", &devfs_ops, devfs_instance(), "dev"). */
void *devfs_instance(void);
extern const struct vfs_ops devfs_ops;

/* Is this for programs that may use sound: /dev/audio, and /dev/volume to
   `change` it? Everyone may read how loud it is. */
bool devfs_is_sound(const struct vfs_node *node, bool change);
