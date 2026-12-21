#pragma once
#include <stdbool.h>

/* Disks and file systems at boot, and the mount command.

   storage_init finds the disks (IDE, virtio-blk, AHCI, NVMe) and their
   partitions; storage_mount_boot mounts what it finds:
     /       ext2 on ata0 (or the first ext2 found)
     /fat    the first FAT32 file system
     /mnt/X  any other file system, on device X
     /tmp    a tmpfs, /proc the kernel's state
   and starts the block cache's flusher. */
int storage_init(void);              /* how many disks */
bool storage_mount_boot(void);       /* false if nothing could be mounted */

/* mount SOURCE PATH [TYPE]: SOURCE is a block device name ("vda1"),
   "tmpfs" or "proc"; TYPE is ext2, fat32, tmpfs, proc or auto (the
   default: whatever the device holds). 0 or -errno. */
int storage_mount(const char *source, const char *path, const char *type);

/* Put every change on the disks (shutdown, reboot, the end of a test). */
void storage_sync(void);
