# The storage stack

From the bottom up:

```
 disk drivers     ata.c (IDE, PIO + DMA)  virtio_blk.c  ahci.c  nvme.c
                         \                   |            |       /
 block devices                       blockdev.c   (+ partition.c)
                                         |
 block cache                          bcache.c   (read-ahead, write-back, flusher, mapped pages)
                                         |
 file systems   ext2.c + journal.c   fat.c   exfat.c   ext4.c, ntfs.c (read only)   tmpfs.c   procfs.c
                          \        |         |          /
 VFS                               vfs.c   (mount table, a lock per mount and per file)
                                         |
 callers              system calls, the shell, ELF loading, swap, mmap
```

`storage.c` ties them together at boot and for the `mount` command. `fsprobe.c`
says what a disk holds and whose it is. An unlocked encrypted disk (`crypt.c`) is a
block device on top of another one.

## Whose disk it is

A computer that inos starts on may have other systems on its disks. inos writes by
itself only to what is **marked** as its own. The mark is the file system's label,
which every system shows and can set:

| Label | On | What inos does |
| --- | --- | --- |
| `inos-root` | ext2, ext3 | Starts from it (`/`) |
| `inos-data` | ext2, ext3, FAT32, exFAT | Mounts it to read and write: the first FAT32 at `/fat`, others at `/mnt/NAME` |
| anything else, or none | whatever inos knows | Mounts it at `/mnt/NAME` to **read only** |

Capitals make no difference, since FAT has only those. To mark a disk from Linux:
`e2label /dev/sdX1 inos-data`, `fatlabel /dev/sdX1 INOS-DATA` or
`exfatlabel /dev/sdX1 inos-data`. `/bin/mkfs` makes a new disk that is marked.

- **Without a root disk** inos says so, and says how to mark one. It does not try the
  others. `root=vda1` on the kernel's command line (`limine.conf`) starts from that disk,
  marked or not.
- **When asked**, by root, another system's disk can be changed until it is unmounted:
  `mount -w vda1 /mnt/x`, or **Allow changes** in the Disks app. `mount -r` is the
  other way round. NTFS and ext4 stay read-only: there is no code that writes them.
- **Set-user-id programs** on a disk that is not marked run as whoever starts them.
- A stick with an old label is somebody else's too, also one that an older inos used.

Read-only is kept at two levels. The VFS refuses changes with `EROFS`. Below
it `blockdev_write` refuses any device that has not been opened to write
(`blockdev.may_write`), so a mistake in a file system driver cannot get
through either. "Read-only" also means no small changes: no mount count, no dirty mark, no
replay of a journal. `make disktest` boots inos beside a disk with FAT32, ext4, ext3
and NTFS, uses all four, and compares every byte afterwards.

`/proc/volumes` has a line `holds NAME TYPE inos|other` for each of them.

## Block devices (`blockdev.h`)

Every disk and every partition is a `struct blockdev`: a name (`ata0`,
`vda`, `sda`, `nvme0`, `vda1`), its size in 512-byte sectors, and either a
driver (`struct blockdev_ops`) or a parent and a start sector (a partition).
Everyone else uses `blockdev_read`/`blockdev_write(dev, lba, count, buffer)`,
which check the range, translate a partition to its disk and go through the
block cache.

**Requests** (item 82). A driver that can queue has `submit` instead of
`read` and `write`, and a `depth`: how many requests its disk works on at
once. `struct blk_request` is one command: read, write or flush, a place on
the disk and a list of pieces of memory. Whoever wants one takes it from the
disk's fixed set (`blockdev_request_get`), fills it in, and sends it
(`blockdev_submit`). The disk's interrupt ends in `blockdev_complete`, which
wakes the thread in `blockdev_wait`, or calls the request's `finished`, so
that nobody need wait at all. Drivers without a queue (IDE, USB) do each
request when it is submitted.

- An interrupt that does not come is not fatal: a waiting thread looks at the
  disk itself every 20 ms (`poll`). A disk that has not answered for 10
  seconds is stopped, and everything it had fails (`give_up`).
- `msi.c` gives a driver message interrupts (MSI-X or MSI): `msi_enable` with
  a handler per queue, spread over the CPUs. Without them, disks are polled.

**Sector sizes** (item 88). Everything above the drivers counts in 512-byte
sectors. A disk whose own sectors are bigger says so in `sector_size`; a
transfer that does not line up with them goes through a buffer, and a write
of part of one reads the rest first. The cache's blocks are 4 KiB, so this
hardly ever happens.

**Errors** (item 41). `blockdev_transfer` splits a transfer to the driver's
`max_sectors` and handles errors for every driver; the cache's own requests
come here when they fail:

- a failed one is tried up to 3 times, after the driver's `reset` (IDE: a
  software reset of the channel; AHCI: the port is stopped, its error bits
  cleared and started again);
- a transfer that still fails is reported with its sector and counted;
- after 8 failed transfers the disk becomes read-only, so a dying disk is
  not written half-way.

`disk` shows the counts. `disk fail DEV N` makes the next N driver calls on
a disk fail, to try this (the self-test does).

## Disk drivers

| Driver | Finds | Names | At once | Notes |
| --- | --- | --- | --- | --- |
| `ata.c` | the PIIX/ICH IDE controller | `ata0`, `ata1` | 1 | PIO and bus-master DMA (IRQ 14), 28-bit LBA, 255 sectors per command |
| `virtio_blk.c` | PCI 1AF4:1001 (legacy virtio) | `vda` ... | 32 | one virtqueue, indirect descriptors, MSI-X, `FLUSH` and `BLK_SIZE` if offered |
| `ahci.c` | class 01:06:01, BAR 5 | `sda` ... | 32 | READ/WRITE FPDMA QUEUED (NCQ) if the disk has it, else one DMA command at a time; MSI |
| `nvme.c` | class 01:08:02, BAR 0 | `nvme0` ... | 63 | admin queue + an I/O queue per CPU, each with its own MSI-X interrupt on that CPU; namespace 1, PRP lists, sectors of 512 to 4096 bytes |

A flush may not be mixed with NCQ commands, so on AHCI it waits until the
disk is idle and keeps others out meanwhile (`flush_alone`).

## Partitions (`partition.c`, item 45)

When a whole disk is added, sector 0 is read. 55 AA at its end and valid
boot flags mean an MBR (the boot sectors of FAT, NTFS and exFAT also end with
55 AA, so one that names such a file system is left alone). Type 0xEE means GPT: the header in
sector 1 says where its table is. Each partition becomes a block device
named after the disk (`ata0p1`, `vda1`). Extended MBR partitions are not
followed. The CRCs in a GPT are not checked.

## The block cache (`bcache.c`, item 3)

4 KiB blocks, up to 1024 of them, least recently used out first, keyed by
(disk, block).

- **Locks** (item 84): the cache is split in 8 shards, each with its own
  spinlock, hash table and LRU list; 16 blocks in a row share one. The lock
  is held to look things up, never while the disk works or data is copied:
  for that a thread sets the block's `busy` flag, and whoever wants the same
  block sleeps until it is clear. An interrupt may clear it, so a read-ahead
  needs no thread. `locks` shows the eight.
- **Read-ahead** (item 82): for each disk the cache follows up to 4 readers
  that go through it in order. Their next blocks (2, then 4, up to 16) are
  asked for in one request that nobody waits for. The first of them is
  marked: when it is wanted, the next lot is asked for, so a steady reader
  always has blocks ready.
- **Write-back** (the default): a write changes the cached block and marks
  it dirty. It reaches the disk when it is evicted, on `sync`, or from the
  `bflush` thread, every 2 seconds or when half of a shard is dirty. A flush
  goes in block order, puts neighbours in one request and has up to 16
  requests under way. `cache writeback off` switches to write-through.
- **Mapped pages** (item 83): a program that maps a file gets the cache's
  own page. In a private mapping (and the program's own code and data) it is
  read-only, and copied when the program first writes to it. If the block
  changes on the disk side later, the cache takes a new page and the program
  keeps the old one, so a running program does not change under it. In a
  `MAP_SHARED` mapping the program writes to the cache's page itself: `read`
  sees it at once, and the mapping sees what `write` does. Such a page stays
  cached while it is mapped (at most half of a shard).

  This needs the page to be one whole block of the cache: 8 sectors in a
  row, starting at a multiple of 8. With 4 KiB file system blocks (the root
  disk) that is always so. Where it is not (a hole, small FAT clusters, a
  1 KiB-block file system whose blocks do not line up), and on tmpfs,
  the mapping has a copy as before: written back by `msync`, `munmap` and
  the end of the program.

## File systems

The drivers keep their state in an instance (`struct ext2_fs`,
`struct fat_fs`, ...), which `vfs_mount` stores and every node carries in
`vfs_node.fs`, so one driver can mount several disks.

### ext2

- **Indirect blocks** (item 39): the last four blocks of block numbers read
  are kept per instance (each under its own small lock, since readers run at
  once), so reading a big file does not read the same indirect block for
  each of its data blocks.
- **Contiguous runs** (item 39): a file's new block is taken right after
  its previous one if that is free.
- **Clean/dirty** (item 40), without a journal: before its first change after
  a sync, the driver clears the superblock's VALID bit and writes it out at
  once; a sync puts everything on the disk, then sets VALID again. A file
  system found not clean at boot is checked: the free block and inode counts
  of every group and the superblock are recounted from the bitmaps and
  fixed, and the root directory must still be a directory (otherwise it is
  mounted read-only). Deeper repairs are `e2fsck`'s job.
- **Writing at once** (item 85): every change is an operation, between
  `begin_op` and `end_op`. Writes to different files run at the same time.
  They take turns only for the metadata (`fs->meta`: the bitmaps, inodes and
  block pointers), not while the data moves.

#### The journal (`journal.c`, item 87)

A file system made with a journal (`mke2fs -J size=4`, or `-t ext3`) keeps
one, in ext3's own format. The root disk has one. A crash at any moment then
leaves every operation done or not done at all: no lost blocks, no file with
half its name, and no `e2fsck` needed.

1. Operations put the metadata blocks they change in the running
   **transaction**, in memory. Nothing of it reaches the block cache, so
   nothing can reach the disk early. Reading metadata asks the transaction
   first (`journal_read`).
2. Every 2 seconds, on `sync`, or when it is full, the transaction is
   **committed**. File data written so far goes to the disk; then the blocks,
   with a descriptor that says where they belong, go to the journal; then a
   commit block. The disk is told to flush between these three.
3. Only then do the blocks go to their places, through the cache.

After a crash `INCOMPAT_RECOVER` is set in the superblock. The next mount
(ours, Linux's or `e2fsck`'s) copies each complete transaction to its place
again and ignores one without its commit block. `sync`, `umount` and
`shutdown` empty the journal and clear the mark.

- File data is not journaled, but it is on the disk before the metadata that
  points to it (ext3's `data=ordered`), so a file never shows blocks that
  were someone else's.
- A freed block is not used again before the commit (`fs->frozen`): the
  crash could bring back the file that had it.
- Each operation says beforehand how many blocks it can change at most, so a
  transaction always has room for whole operations. A write of more than 32
  blocks is several operations.
- A journal with features we do not know, one on another disk, or one that
  is too small for the disk means a read-only mount, with a message. A disk
  without a journal works as before.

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
  entries that point outside the disk end their chain there, and the free
  clusters are counted again.
- **Free count** (item 86): the FSInfo sector's count of free clusters is
  read at mount (if the disk is clean) and written at each sync, before the
  clean mark. So `df` need not walk the FAT, and Linux and `fsck.fat` find
  the right number.
- **Writing at once** (item 85): as in ext2, writes to different files only
  take turns for the FAT and the directory entries (`fs->meta`).
- **Big sectors** (item 88): the boot sector's numbers may count sectors of
  512 to 4096 bytes.

### ext4, and other systems' ext2 and ext3 (`ext4.c`)

A reader: it has no code that writes. `ext2.c` keeps the disks that inos may
change; everything else of that family comes here, because `ext2.c` replays the journal and
marks the disk when it mounts it.

- It knows extents, 64-bit block numbers, inline data, big directories (read in
  order, without the index), `meta_bg`, `flex_bg`, checksums (not checked), and
  symbolic links as `ext2.c` does.
- **After a crash** the newest changes are only in the journal. They are not put in
  their places. The driver remembers which blocks the journal has newer copies of
  and reads those from there, so the files are right and the disk stays as it was.
- A disk with a feature that changes how files are read and that we do not know is
  refused, by name. Encrypted directories and files give an error.

### NTFS (`ntfs.c`)

A reader too. Files of any size, sparse and compressed ones, names in any
language. The file system's own files (`$MFT` and so on) are left out. Records are checked with their update
sequence, so a half-written one is an error, not wrong data. Not read: encrypted
files, and those that Windows keeps elsewhere (files that are only in OneDrive, or
packed by "CompactOS"): opening one gives an error. The owner and rights are not
Windows' own: all of it is root's, and everyone can read it.

A Windows that went to sleep instead of shutting down ("fast startup") may have
newer changes in its memory image. inos shows what is on the disk.

### exFAT (`exfat.c`)

Reads and writes, since big sticks and memory cards come with it. Clusters up to
32 MiB, names in any language with the disk's own table of capitals, files
without a chain (contiguous) as well as with one. The dirty mark is set before the
first change and cleared by a sync, as Windows and Linux do. There is no journal: after
a power cut in the middle of a change, `fsck.exfat` may have to find lost clusters.

### Names

A name in inos has at most 63 bytes. Of a longer one on ext4, NTFS or exFAT the
start is shown, as many whole characters as fit, and the file can be opened by that. If
two begin alike, that is the first of them.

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
  allows (`shared_reads`; all four do), changes of names take it alone. A
  slow disk no longer holds up the others. The table has its own
  reader-writer lock, taken shared by every call and alone by
  `mount`/`umount`. Lock order: table, then one mount (a listing may also
  take a mount inside the one it lists: parent before child), then one file.
- Writing takes the mount shared too if the driver can tell its files apart
  (`file_key`; ext2 and FAT32), and then the file's own lock, one of 16 per
  mount: alone to write, shared to read. So programs that write different
  files do not wait for each other, and one that reads never sees half of
  a write.
- A small mutex guards the table's own fields, so that `/proc/mounts` and `/proc/volumes`, which are read with the
  table held shared already, do not take it a second time: that waited for ever if a `mount` got in line in between.
- A node kept beyond one call (an open file, a mapped program, a shared
  mapping, the swap file) holds its mount (`vfs_hold`/`vfs_release`), and
  `umount` refuses while any is held, or while another mount sits inside.
- A write at `VFS_APPEND` goes to the end of the file as it is under the file's lock, so programs
  that add to one file at once (`O_APPEND`) do not write over each other.
- `vfs_commit` makes every mount safe from a crash: the flusher calls it every
  2 seconds. For a journal that is a commit; the rest is synced.
  `vfs_sync` also marks everything clean:
  `sync` (the command and the system call), `shutdown`, `reboot` and the end of the self-test call
  `storage_sync`, which also flushes the cache and the disks' own caches.

## Encrypted disks

inos opens and makes disks in **LUKS**, Linux's format, so `cryptsetup` opens what
inos made and the other way round. `/bin/cryptdisk` and the Disks app do it:

```
cryptdisk format vdb        make vdb an encrypted disk: what was on it is lost
cryptdisk open vdb          ask for the passphrase; it is then mounted at /mnt/crypt0
cryptdisk close crypt0      unmount it and lock it again
```

The work is split so that the kernel has little of it:

- **`cryptdisk`** (`user/commands/cryptdisk`) reads the header, LUKS1 or LUKS2, and makes the key
  from the passphrase: Argon2id, Argon2i or PBKDF2. A new disk gets LUKS2 with
  Argon2id and an eighth of the computer's memory (32 to 256 MiB), and an ext3
  file system in it, marked `inos-data`. The passphrase never reaches the kernel.
- **The kernel** (`crypt.c`, `aes.c`) gets the key and where the data is (`disk_crypt`,
  system call 39), and shows a new disk, `crypt0`. Each sector is AES-XTS with its own
  number (`aes-xts-plain64`, with 128 or 256 bits), Linux's default. `aes.c` has no tables and no
  branches that depend on the key, so its timing says nothing about it. It does not
  use the CPU's AES instructions, because they need registers that belong to the programs.

What is in it follows the same rule about marks. While it is open, nobody can write to
the disk under it. Closing it wipes the key, and has the block cache forget what was
decrypted. If the stick is pulled out while it is open, the key goes too.

What encryption is for: a disk that is lost or stolen while locked. While it is open,
its files are protected by their permissions only. And:

- Other ciphers than AES-XTS are refused, by name.
- Changing or adding a passphrase needs `cryptsetup` on Linux.
- `/`, the swap file and what a program copied elsewhere are not encrypted.
- XTS hides contents, but does not notice when somebody changed them.
- A forgotten passphrase cannot be got round. Nor can a damaged header, without a copy of it.

## Disks that are pulled out

A USB stick can go at any moment (item 52). `usb_storage.c` then calls
`storage_disk_removed`:

1. The disk is marked `gone`. Transfers fail at once, with no retries and no
   messages, so whoever waits for it lets go of its locks.
2. `vfs_unmount_lost` takes its mounts away, used or not. An open file or a
   mapping stays, but its node belongs to no mount any more, and every call for
   it fails (`EIO`). The mount's slot is free again once the last one is closed.
3. `blockdev_remove` waits until nobody is inside a call for the disk (`users`),
   has the cache forget its blocks (`bcache_forget_disk`), changed ones too, and
   takes the disk and its partitions out of the table. The structs are used again
   for the next stick, never freed: somebody may just have looked one up.

A stick that comes after boot is mounted at `/mnt/NAME` (`storage_disk_added`).
One that was pulled out while mounted is checked then, or its journal is replayed.
To lose nothing, unmount it first (`umount`, or the Disks app).

Set-user-id programs on a stick run as whoever starts them (`VFS_NO_SET_IDS`):
anyone could make a stick with a root shell on it. If the disk that INOS runs from
is pulled out, `/` stays, and every call for it fails.

## Shell commands

| Command | What |
| --- | --- |
| `disk` | every block device: size, KiB read and written, retries, failures, requests at once (and the most there were), interrupts or polled |
| `disk fail DEV N` | make DEV's next N transfers fail (to test error handling) |
| `mount` | the mounts |
| `mount SRC PATH [TYPE]` | mount a device (`vda1`), `tmpfs` or `proc` at PATH; TYPE is ext2, ext4, fat32, exfat, ntfs, tmpfs, proc or auto. Another system's disk can then only be read |
| `umount PATH` | unmount (synced first) |
| `sync` | put every change on the disks now |
| `cache [writeback on\|off]` | cache figures; write-back or write-through |
| `locks` | how often each lock was waited for: the cache's, the mounts' |
| `sector [DEV] N`, `write [DEV] N TEXT` | show or overwrite one sector (ata0 if no DEV) |
| `run diskbench DIR [MiB]` | time writing and reading a big file |
| `run filestress DIR [ROUNDS [WRITERS]]` | several programs write, rename, read back and delete files at once; `filestress verify DIR` checks what is there |
| `run mmaptest file DIR` | a mapped file, and the same file read and written, must be one |

`diskbench`, `filestress` and `mmaptest` are only on the test disk (`make run TESTS=1`).

Programs have `/bin/mount` (with `-w` and `-r`), `/bin/umount`, `/bin/mkfs` and `/bin/cryptdisk` (system calls 34 to 39),
and people the Disks app ([apps.md](apps.md#disks)).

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

then `disk`, `mount`, and `ls /mnt`. For a disk with 4 KiB sectors add
`,logical_block_size=4096,physical_block_size=4096` to the `nvme` or
`virtio-blk-pci` device, and `4096` to `make_disk.py`'s arguments if it has
a partition table.

The new drivers have two tests of their own ([testing.md](testing.md#storage)):
`make fstest` for the drivers on this computer, and `make disktest` for inos beside
another system's disks. To see that by hand, give QEMU a disk of your own making:

```bash
truncate -s 64M other.img && mke2fs -t ext4 -L other other.img
# add to QEMU: -drive id=o,file=other.img,format=raw,if=none -device virtio-blk-pci,drive=o
```

It shows as `vda`, `mount` says that it is read-only, `save /mnt/vda/x.txt hello` is refused, and `sha256sum
other.img` gives the same before and after. Never try it with a real disk that has the only copy of something.

`make crashtest` tries the journal ([`tests/crash.py`](../tests/crash.py)).
QEMU logs every write and flush of two ext3 disks while `filestress` works
on them. For 120 moments in that log (`CRASHES=N`: N on each disk) the test
makes the disk a power cut would have left: all up to the last flush, and
any part of what came after. `e2fsck` must replay the journal and find
nothing else wrong, and every file with its final name must be complete. inos then
mounts four of these disks itself.
