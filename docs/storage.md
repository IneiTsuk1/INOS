# The storage stack

From the bottom up:

```
 disk drivers     ata.c (IDE, PIO + DMA)  virtio_blk.c  ahci.c  nvme.c
                         \                   |            |       /
 block devices                       blockdev.c   (+ partition.c)
                                         |
 block cache                          bcache.c   (read-ahead, write-back, flusher)
                                         |
 file systems        ext2.c     fat.c     tmpfs.c     procfs.c
                          \        |         |          /
 VFS                               vfs.c   (mount table, a lock per mount)
                                         |
 callers              system calls, the shell, ELF loading, swap, mmap
```

`storage.c` ties them together at boot and for the `mount` command.

## Block devices (`blockdev.h`)

Every disk and every partition is a `struct blockdev`: a name (`ata0`,
`vda`, `sda`, `nvme0`, `vda1`), its size in 512-byte sectors, and either a
driver (`struct blockdev_ops`: read, write, flush, reset) or a parent and a
start sector (a partition). Everyone else uses
`blockdev_read`/`blockdev_write(dev, lba, count, buffer)`, which check the
range, translate a partition to its disk and go through the block cache.

`blockdev_transfer` is the one place that calls a driver. It splits a
transfer to the driver's `max_sectors` and handles errors for every driver
(item 41):

- a failed call is tried up to 3 times, after the driver's `reset` (IDE: a
  software reset of the channel; AHCI: the port is stopped, its error bits
  cleared and started again);
- a transfer that still fails is reported with its sector and counted;
- after 8 failed transfers the disk becomes read-only, so a dying disk is
  not written half-way.

`disk` shows the counts. `disk fail DEV N` makes the next N driver calls on
a disk fail, to try this (the self-test does).

## Disk drivers

All four are polled: a request is sent and the driver waits for it with
`pause`, then yields the CPU if it takes longer. One request at a time per
disk. IDE keeps its IRQ-driven DMA.

| Driver | Finds | Names | Notes |
| --- | --- | --- | --- |
| `ata.c` | the PIIX/ICH IDE controller | `ata0`, `ata1` | PIO and bus-master DMA, 28-bit LBA, 255 sectors per command |
| `virtio_blk.c` | PCI 1AF4:1001 (legacy virtio) | `vda` ... | one virtqueue, a 64 KiB bounce buffer, `FLUSH` if offered |
| `ahci.c` | class 01:06:01, BAR 5 | `sda` ... | slot 0 per port, READ/WRITE DMA EXT (48-bit), a PRD per physical piece |
| `nvme.c` | class 01:08:02, BAR 0 | `nvme0` ... | admin queue + one I/O queue of 64, namespace 1, PRP lists, 512-byte sectors only |

## Partitions (`partition.c`, item 45)

When a whole disk is added, sector 0 is read. 55 AA at its end and valid
boot flags mean an MBR (a FAT boot sector also ends with 55 AA, so one
whose type text says FAT is left alone). Type 0xEE means GPT: the header in
sector 1 says where its table is. Each partition becomes a block device
named after the disk (`ata0p1`, `vda1`). Extended MBR partitions are not
followed. The CRCs in a GPT are not checked.

## The block cache (`bcache.c`, item 3)

4 KiB blocks, up to 1024 of them, least recently used out first, keyed by
(disk, block).

- **Read-ahead**: a miss on the block after the last miss means the disk is
  being read in order, so the next blocks (2, then 4, up to 16) are read in
  the same transfer.
- **Write-back** (the default): a write changes the cached block and marks
  its sectors dirty. They reach the disk when the block is evicted, on
  `sync`, or from the `bflush` thread every 2 seconds. A flush writes in
  block order. `cache writeback off` switches to write-through.

## File systems

The drivers keep their state in an instance (`struct ext2_fs`,
`struct fat_fs`, ...), which `vfs_mount` stores and every node carries in
`vfs_node.fs`, so one driver can mount several disks.

### ext2

- **Indirect blocks** (item 39): the last block of block numbers read is
  kept per instance (under its own small lock, since readers run at once),
  so reading a big file does not read the same indirect block for each of
  its data blocks.
- **Contiguous runs** (item 39): a file's new block is taken right after
  its previous one if that is free.
- **Clean/dirty** (item 40): before its first change after a sync, the
  driver clears the superblock's VALID bit and writes it out at once; a
  sync puts everything on the disk, then sets VALID again. A file system
  found not clean at boot is checked: the free block and inode counts of
  every group and the superblock are recounted from the bitmaps and fixed,
  and the root directory must still be a directory (otherwise it is
  mounted read-only). Deeper repairs are `e2fsck`'s job.

### FAT32

- **Long names** (item 12): reading gathers the VFAT pieces before an 8.3
  entry (checking their checksum); a file can be named by its long or its
  8.3 name. A new name that does not fit 8.3, or has mixed case, gets
  long-name pieces and an alias such as `LONGNA~1.TXT`. Only ASCII names
  are kept long; others show their 8.3 name.
- **Cluster position** (item 2): an open file remembers the cluster its
  last read or write reached (`vfs_node.hint`), so reading or appending in
  order no longer walks the chain from the start each time. The hint is
  ignored once any chain has been freed since.
- **Clean/dirty** (item 40): bit 0 of byte 65 of the boot sector, as Linux
  and `fsck.fat` use it. At boot after a crash the whole FAT is walked:
  entries that point outside the disk end their chain there, and the
  FSInfo free count is marked unknown.

### tmpfs (item 46)

Files in kernel memory (at most 16 MiB in all), mounted at `/tmp`. Nodes
are found by a number that is never reused, so an open file whose name was
deleted fails cleanly instead of reading freed memory.

### /proc (item 47)

`meminfo`, `stat`, `tasks`, `volumes`, `uptime`, `cpuinfo`, `mounts`, `disks`, `interrupts`, `locks`,
`threads`, `cache`, `net`, `netcard`, `cmdline`, and a directory per thread with `status`; `self` is the
caller. A file's text is made when it is read, by running the same
printing functions the shell commands use, with the output caught in
memory (`print_into_start`).

## The VFS (`vfs.c`, item 4)

- The mount table holds up to 16 mounts. A mount point need not exist in the
  file system below; it shows in its parent's listing anyway.
- Each mount has a sleeping reader-writer lock (`struct rwmutex`, in
  `mutex.c`): lookups, listings and reads take it shared when the driver
  allows (`shared_reads`; all four do), every change takes it alone. A
  slow disk no longer holds up the others. The table has its own
  reader-writer lock, taken shared by every call and alone by
  `mount`/`umount`. Lock order: table, then one mount (a listing may also
  take a mount inside the one it lists: parent before child).
- A small mutex guards the table's own fields, so that `/proc/mounts` and `/proc/volumes`, which are read with the
  table held shared already, do not take it a second time: that waited for ever if a `mount` got in line in between.
- A node kept beyond one call (an open file, a mapped program, a shared
  mapping, the swap file) holds its mount (`vfs_hold`/`vfs_release`), and
  `umount` refuses while any is held, or while another mount sits inside.
- A write at `VFS_APPEND` goes to the end of the file as it is under the mount's lock, so programs
  that add to one file at once (`O_APPEND`) do not write over each other.
- `vfs_sync` syncs every mount: the flusher calls it every 2 seconds, and
  `sync` (the command and the system call), `shutdown`, `reboot` and the end of the self-test call
  `storage_sync`, which also flushes the cache and the disks' own caches.

## Shell commands

| Command | What |
| --- | --- |
| `disk` | every block device: size, KiB read and written, retries, failures |
| `disk fail DEV N` | make DEV's next N transfers fail (to test error handling) |
| `mount` | the mounts |
| `mount SRC PATH [TYPE]` | mount a device (`vda1`), `tmpfs` or `proc` at PATH; TYPE is ext2, fat32, tmpfs, proc or auto |
| `umount PATH` | unmount (synced first) |
| `sync` | put every change on the disks now |
| `cache [writeback on\|off]` | cache figures; write-back or write-through |
| `sector [DEV] N`, `write [DEV] N TEXT` | show or overwrite one sector (ata0 if no DEV) |
| `run diskbench DIR [MiB]` | time writing and reading a big file |

Programs have `/bin/mount` and `/bin/umount` (system calls 34 and 35), and people the Disks app ([apps.md](apps.md#disks)).

## Testing in QEMU

`make test` runs all of this (see the storage lines in
`root/tests/selftest.sh`). To try the other drivers by hand, add disks to
QEMU, for example:

```bash
python3 tools/make_disk.py extra.img 16 gpt build/part.img   # after make test
qemu-system-x86_64 ... \
  -drive id=vd,file=extra.img,format=raw,if=none \
  -device virtio-blk-pci,drive=vd,disable-legacy=off,disable-modern=on
# or: -device ide-hd,drive=vd,bus=ide.0        (AHCI)
# or: -device nvme,serial=x,drive=vd           (NVMe)
```

then `disk`, `mount`, and `ls /mnt`.
