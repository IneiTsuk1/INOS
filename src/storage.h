#pragma once
#include <stdbool.h>

struct blockdev;

/* Disks and file systems at boot, and the mount command.

   storage_init finds the disks (IDE, virtio-blk, AHCI, NVMe) and their
   partitions; storage_mount_boot mounts what it finds:
     /       ext2 on ata0 (or the first ext2 found)
     /fat    the first FAT32 file system
     /mnt/X  any other file system, on device X
     /tmp    a tmpfs, /proc the kernel's state
   and starts the block cache's flusher. */
bool storage_init(void);             /* false: there is no disk */
bool storage_mount_boot(void);       /* false if nothing could be mounted */

/* mount SOURCE PATH [TYPE]: SOURCE is a block device name ("vda1"),
   "tmpfs" or "proc"; TYPE is ext2, fat32, tmpfs, proc or auto (the
   default: whatever the device holds). 0 or -errno. */
int storage_mount(const char *source, const char *path, const char *type);

/* A driver has added a disk (blockdev_add). At boot storage_mount_boot does the
   rest; later, what is on it is mounted now, at /mnt/NAME. */
void storage_disk_added(struct blockdev *disk);

/* A disk was pulled out: unmount what is on it, and remove it. False if it
   cannot go, because INOS runs from it: then its struct stays in use. */
bool storage_disk_removed(struct blockdev *disk);

/* The same for a disk whose device was cut off (guard_on_cut), with requests
   that will never be answered. */
void storage_disk_lost(struct blockdev *disk);

/* Put every change on the disks (shutdown, reboot, the end of a test). */
void storage_sync(void);
