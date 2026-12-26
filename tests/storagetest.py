#!/usr/bin/env python3
"""Storage tests that need the machine to start more than once (item 92;
make storagetest):

  load    every disk driver and file system busy at once, then a clean
          shutdown: e2fsck and fsck.fat must find nothing to repair
  crash   QEMU is killed in the middle of many small changes, several times:
          inos must notice, check the disks and mount them, what was synced
          before must be there, and e2fsck must be able to repair the rest
  damage  debugfs breaks a disk that is switched off: wrong free counts must
          be put right at the next boot, a disk whose root is no longer a
          directory must not be written to, and a file whose blocks are the
          file system's own must not take them along when it is removed

    tests/storagetest.py DIRECTORY QEMU-ARGUMENTS...

DIRECTORY has the disk images (test-root.img and so on), which the QEMU
arguments name too; they are changed. MKE2FS's folder has e2fsck and debugfs.
Python's standard library only."""
import os, random, re, shutil, subprocess, sys, time

import hwtest
from hwtest import BOOT_TIMEOUT, Machine, results

EXT2 = ("test-root.img", "test-vdisk.img", "test-sdisk.img", "test-ndisk.img", "test-udisk.img", "test-n4disk.img")
FAT = ("test-disk.img", "test-v4disk.img")
PARTITION = 1 << 20                                  # where tools/make_disk.py puts the file system
CRASHES = 4


def check(name, ok, machine=None):
    hwtest.check(name, ok, machine)
    return ok


def tool(name):
    """e2fsprogs is often outside the PATH of an ordinary user."""
    return shutil.which(name) or shutil.which(name, path="/sbin:/usr/sbin") or name


class Disk:
    """The ext2 file system in an image, as a file of its own while a tool of
    the host works on it."""
    def __init__(self, folder, name):
        self.image = os.path.join(folder, name)
        self.start = 0 if name in ("test-root.img", "test-ndisk.img") else PARTITION
        self.copy = self.image + ".fs"

    def take_out(self):
        with open(self.image, "rb") as f:
            f.seek(self.start)
            data = f.read()
        with open(self.copy, "wb") as f:
            f.write(data)

    def put_back(self):
        with open(self.copy, "rb") as f:
            data = f.read()
        with open(self.image, "r+b") as f:
            f.seek(self.start)
            f.write(data)

    def fsck(self, *options):
        """e2fsck's exit code and what it says. The image is not changed."""
        self.take_out()
        done = subprocess.run([tool("e2fsck"), "-f", *options, self.copy], capture_output=True, text=True)
        os.remove(self.copy)
        return done.returncode, done.stdout + done.stderr

    def debugfs(self, *requests):
        """Do these to the image, and return what debugfs said."""
        self.take_out()
        said = ""
        for request in requests:
            done = subprocess.run([tool("debugfs"), "-w", "-R", request, self.copy], check=True,
                                  capture_output=True, text=True)
            said += done.stdout
        self.put_back()
        return said


def all_clean(folder, when):
    for name in EXT2:
        code, said = Disk(folder, name).fsck("-n")
        if not check("%s: e2fsck finds nothing wrong in %s" % (when, name), code == 0):
            print(said)
    for name in FAT:
        done = subprocess.run([tool("fsck.fat"), "-n", os.path.join(folder, name)], capture_output=True, text=True)
        if not check("%s: fsck.fat finds nothing wrong in %s" % (when, name), done.returncode == 0):
            print(done.stdout + done.stderr)


def boot(args, what):
    m = Machine(args)
    if not check("%s: boots to the shell" % what, m.read_until("Type help and press Enter.", BOOT_TIMEOUT), m):
        m.stop()
        return None
    return m


def script(m, what, timeout=120):
    """Run tests/storage.sh; did it end well?"""
    start = len(m.out)
    m.type("run sh /tests/storage.sh %s\r" % what)
    return m.read_until("storage: ", timeout, start) and m.read_until("all well", 2, start)


def shut_down(m, what):
    m.type("shutdown\r")
    check("%s: switches off" % what, m.wait_exit() == 0, m)
    m.stop()


def test_load(folder, args):
    m = boot(args, "load")
    if m is None:
        return
    try:
        check("load: eight file systems written at once, every byte right", script(m, "together", 240), m)
        start = len(m.out)
        m.command("disk", "nvme0")
        check("load: no disk had an error", b"failed 0" in m.out[start:] and b"read-only" not in m.out[start:], m)
        shut_down(m, "load")
    finally:
        m.stop()
    all_clean(folder, "load")


def test_crash(folder, args):
    m = boot(args, "crash")
    if m is None:
        return
    try:
        check("crash: files to keep are written and synced", script(m, "keep"), m)
        for i in range(CRASHES):
            what = "crash %d" % (i + 1)
            # The second time every write goes to the disk at once: then the crash
            # comes in the middle of a change, not only between two flushes.
            m.command("cache writeback " + ("off" if i % 2 else "on"), "root:")
            m.type("run sh /tests/storage.sh churn\r")
            check(what + ": many changes are on their way", m.read_until("storage: churning", 30), m)
            m.read_until("\0never\0", random.uniform(2.5, 6))       # past a flush or two, and into the next
            m.stop()                                                # SIGKILL: as if the power went
            broken = sum(Disk(folder, name).fsck("-n")[0] != 0 for name in EXT2)
            print("storagetest: %s left %d of %d ext2 disks for e2fsck to repair" % (what, broken, len(EXT2)), flush=True)
            for name in EXT2:
                code, said = Disk(folder, name).fsck("-y")
                if not check("%s: %s can be repaired" % (what, name), code in (0, 1)):
                    print(said)
            m = boot(args, what)
            if m is None:
                return
            check(what + ": inos sees that the disks were not unmounted", b"not cleanly unmounted" in m.out, m)
            check(what + ": and mounts them all to write", b"mounting read-only" not in m.out, m)
            check(what + ": what was synced is still there", script(m, "kept"), m)
            check(what + ": what was not can be removed", script(m, "clean"), m)
        check("crash: every disk can still be written", script(m, "together", 240), m)
        shut_down(m, "crash")
    finally:
        if m:
            m.stop()


def test_damage(folder, args):
    root, extra, third = (Disk(folder, name) for name in ("test-root.img", "test-vdisk.img", "test-sdisk.img"))
    root.debugfs("set_super_value free_blocks_count 7", "set_super_value free_inodes_count 7",
                 "set_block_group 0 free_blocks_count 3", "set_super_value state 0")
    extra.debugfs("set_inode_field / mode 0100644", "set_super_value state 0")
    # As a crash leaves it when an indirect block was not written: numbers that
    # mean something else. Here the block bitmap, and the inode table with the root.
    bitmap, table = (int(re.search(what + r" at (\d+)", third.debugfs("show_super_stats")).group(1))
                     for what in ("block bitmap", "inode table"))
    third.debugfs("write %s /stale" % __file__, "set_inode_field /stale block[0] %d" % bitmap,
                  "set_inode_field /stale block[IND] %d" % table)
    check("damage: e2fsck sees what debugfs did", root.fsck("-n")[0] != 0 and extra.fsck("-n")[0] != 0)
    m = boot(args, "damage")
    if m is None:
        return
    try:
        check("damage: wrong free counts are noticed", b"not cleanly unmounted" in m.out, m)
        check("damage: a disk with no root directory is mounted read-only", b"mounting read-only" in m.out, m)
        m.command("save /mnt/vda1/new.txt no", "root:")
        m.command("run rm /mnt/sda1/stale", "root:")
        check("damage: the machine still works", script(m, "-h together"), m)
        shut_down(m, "damage")
    finally:
        m.stop()
    code, said = root.fsck("-n")
    if not check("damage: the free counts are right again", code == 0):
        print(said)
    said = third.debugfs("testb %d" % bitmap, "testb %d" % table, "stat /stale")
    if not check("damage: a file that claims the bitmap can be removed, and the bitmap stays",
                 said.count("marked in use") == 2 and "Inode:" not in said):
        print(said)


def main():
    folder, args = sys.argv[1], sys.argv[2:]
    random.seed(int(os.environ.get("SEED", time.time())))
    fresh = os.path.join(folder, "fresh")
    images = EXT2 + FAT
    shutil.rmtree(fresh, ignore_errors=True)
    os.mkdir(fresh)
    for name in images:
        shutil.copy(os.path.join(folder, name), fresh)
    for test in (test_load, test_crash, test_damage):
        for name in images:                         # each starts with new disks
            shutil.copy(os.path.join(fresh, name), folder)
        test(folder, args)
    shutil.rmtree(fresh)
    passed = sum(results)
    print("storagetest: %d passed, %d failed" % (passed, len(results) - passed))
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()
