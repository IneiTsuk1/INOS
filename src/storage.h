#pragma once
#include <stdbool.h>
#include <stdint.h>

struct blockdev;
struct crypt_setup;

/* Disks and file systems at boot, and the mount command.

   storage_init finds the disks (IDE, virtio-blk, AHCI, NVMe) and their
   partitions; storage_mount_boot mounts what it finds:
     /       the ext2 or ext3 file system marked as inos's root (fsprobe.h),
             or the disk that root=NAME on the kernel's command line says;
             if there is none, the copy in memory (ramdisk.h), if there is one
     /fat    the first FAT32 file system marked as inos's
     /mnt/X  any other file system, on device X
     /tmp    a tmpfs, /proc the kernel's state
   and starts the block cache's flusher.

   Disks that are not marked belong to somebody else. They are opened to read
   only, and nothing on them changes, until mount is asked for MOUNT_WRITE. */
bool storage_init(void);             /* false: there is no disk */
bool storage_mount_boot(bool (*look_again)(void));      /* false if nothing could be mounted */

/* `look_again` looks for disks that were not ready yet, such as a USB stick that
   takes its time. While there is no root it is called for up to 5 seconds, unless
   it returns false: no more will come. */

/* mount SOURCE PATH [TYPE]: SOURCE is a block device name ("vda1"),
   "tmpfs" or "proc"; TYPE is what fs_identify calls it, tmpfs, proc or auto (the
   default: whatever the device holds). `flags`: MOUNT_ (inos/abi.h). 0 or -errno:
   -EROFS for a file system that we can only read and was to be written. */
int storage_mount(const char *source, const char *path, const char *type, int flags);

/* vfs_unmount, after which the disk cannot be written. */
int storage_unmount(const char *path);

/* Is a device in use: mounted, or open as an encrypted disk, itself, a partition of it
   or the disk that it is a part of? Then nobody else may write to it. */
bool storage_in_use(struct blockdev *d);

/* Open the encrypted disk `source` (crypt.h), and mount what is on it as if it had
   just been plugged in. Its name goes into `name`. 0 or -errno: -ENODEV, -EBUSY if it
   is in use, or what crypt_open says. */
int storage_crypt_open(const char *source, const struct crypt_setup *setup, char name[12]);

/* Close it again: -EBUSY while something on it is mounted, -EINVAL if `name` is no open
   encrypted disk. */
int storage_crypt_close(const char *name);

/* Read or write sectors of a device themselves (disk_read, disk_write). -EBUSY for
   writing one that is in use, -EROFS, -EIO, -EINVAL if there are no such sectors. */
int storage_raw_read(const char *source, uint64_t lba, uint32_t count, void *buffer);
int storage_raw_write(const char *source, uint64_t lba, uint32_t count, const void *buffer);

/* A driver has added a disk (blockdev_add). At boot storage_mount_boot does the
   rest; later, what is on it is mounted now, at /mnt/NAME, by the same rules. */
void storage_disk_added(struct blockdev *disk);

/* A disk was pulled out: unmount what is on it, and remove it. False if it
   cannot go, because INOS runs from it: then its struct stays in use. */
bool storage_disk_removed(struct blockdev *disk);

/* The same for a disk whose device was cut off (guard_on_cut), with requests
   that will never be answered. */
void storage_disk_lost(struct blockdev *disk);

/* Put every change on the disks (shutdown, reboot, the end of a test). */
void storage_sync(void);
