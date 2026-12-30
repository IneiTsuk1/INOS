#!/usr/bin/env python3
"""Does the ext2 driver's journal survive a crash, whenever it comes?

    crash.py WORKDIR [POINTS [SEED]]        (make crashtest)

Boots test.iso with two ext3 disks (1 KiB blocks on NVMe, 4 KiB blocks on
virtio-blk) and has several programs write to them at once. QEMU logs
every write and flush the disks get (its blklogwrites driver). Then, for
many moments in that log, this makes the disk that a power cut would have
left: everything up to the last flush, and any part of what came after it.
For each one:
  - e2fsck replays the journal, and must then find nothing to repair;
  - every file that got its real name must be complete and right.
A few of them are also given to inos itself, which must replay the journal
as well, and leave a file system that e2fsck finds nothing wrong with.
Only the standard library, QEMU and e2fsprogs are used."""
import os
import random
import shutil
import struct
import subprocess
import sys

SECTOR = 512
PIECE = 4096                    # what a disk may write or not, by itself
MAGIC = 0x6A736677736872
FLUSH, FUA, DISCARD = 1, 2, 4
SIZE_MIB = 16
DISKS = {"nvme0": 1024, "vda": 4096}

QEMU = ["qemu-system-x86_64", "-M", "q35", "-cpu", "qemu64,+smep,+smap,+rdrand,+fsgsbase",
        "-smp", "4", "-m", "256M", "-serial", "stdio", "-display", "none", "-no-reboot", "-boot", "d",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04", "-device", "piix3-ide,id=piix"]


def tool(*command, ok=(0,)):
    result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, errors="replace")
    if ok is not None and result.returncode not in ok:
        raise RuntimeError(f"{' '.join(command)}: exit code {result.returncode}\n{result.stdout[-3000:]}")
    return result


def boot(work, script, drives):
    """Boot the self-test kernel with `script` as its self-test."""
    root = f"{work}/root.img"
    shutil.copyfile("testroot.img", root)
    with open(f"{work}/script", "w") as f:
        f.write(script)
    tool("debugfs", "-w", "-R", "rm /tests/selftest.sh", root)
    tool("debugfs", "-w", "-R", f"write {work}/script /tests/selftest.sh", root)
    command = QEMU + ["-cdrom", "test.iso", "-drive", f"id=root,file={root},format=raw,if=none",
                      "-device", "ide-hd,drive=root,bus=piix.0,unit=0"] + drives
    result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, timeout=240)
    text = result.stdout.decode(errors="replace").replace("\r", "")
    with open(f"{work}/boot.log", "w") as f:
        f.write(text)
    if result.returncode != 1 or "selftest: PASS" not in text:
        raise RuntimeError(f"inos failed: see {work}/boot.log\n" + text[-1500:])
    return text


def read_log(path):
    """The log (dm-log-writes format): (first sector, flags, data)..."""
    with open(path, "rb") as f:
        magic, _, count, sector = struct.unpack("<QQQI", f.read(28))
        assert magic == MAGIC, "not a write log"
        f.seek(sector)
        for _ in range(count):
            first, sectors, flags, _ = struct.unpack("<QQQQ", f.read(32))
            f.seek(sector - 32, 1)
            data = b"" if flags & DISCARD else f.read(sectors * sector)
            yield first * sector, flags, data


def pattern(seed, length):
    """The same as filestress's."""
    return bytes((seed * 31 + i * 7 + (i >> 8) * 13 + 1) & 255 for i in range(length))


def size_of(seed):
    h = ((seed * 2654435761) & 0xFFFFFFFF) >> 8
    return 100000 + h % 200000 if h % 8 == 0 else h % 20000


expected = {}


def check_files(image, out):
    """Every fNNN.dat on the image: complete and right."""
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    tool("debugfs", "-R", f"rdump /fstress {out}", image)
    checked, wrong = 0, []
    for directory, _, names in os.walk(out):
        for name in names:
            if not (name.startswith("f") and name.endswith(".dat")):
                continue
            seed = int(name[1:-4])
            if seed not in expected:
                expected[seed] = pattern(seed, size_of(seed))
            with open(f"{directory}/{name}", "rb") as f:
                if f.read() != expected[seed]:
                    wrong.append(name)
            checked += 1
    return checked, wrong


def crash_images(base, log, points, rng):
    """For each of `points` moments in the log: the disk after a crash there.
    Half of them are just before a flush: the most can be missing then."""
    entries = list(read_log(log))
    flushes = [i for i, (_, flags, _) in enumerate(entries) if flags & FLUSH and i > 0]
    moments = sorted([rng.choice(flushes) for _ in range(points // 2)] +
                     [rng.randint(1, len(entries)) for _ in range(points - points // 2)])
    durable, pending, at = bytearray(open(base, "rb").read()), [], 0
    for moment in moments:
        for offset, flags, data in entries[at:moment]:
            if flags & FLUSH:
                for o, d in pending:
                    durable[o:o + len(d)] = d
                pending = []
            if flags & FUA:
                durable[offset:offset + len(data)] = data
            elif data:
                pending.append((offset, data))
        at = moment
        image = bytearray(durable)
        share = rng.choice([0, 0.2, 0.5, 0.8, 1])       # how much of it made it
        for o, d in pending:
            for i in range(0, len(d), PIECE):
                if rng.random() < share:
                    image[o + i:o + i + len(d[i:i + PIECE])] = d[i:i + PIECE]
        yield moment, len(entries), image


def main():
    work = sys.argv[1]
    points = int(sys.argv[2]) if len(sys.argv) > 2 else 60
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    rng = random.Random(seed)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    drives = []
    for name, block in DISKS.items():
        base = f"{work}/{name}.base"
        tool(os.environ.get("MKE2FS", "mke2fs"), "-q", "-t", "ext3", "-b", str(block), "-J", "size=4", "-L", "inos-data",
             base, f"{SIZE_MIB}M")
        shutil.copyfile(base, f"{work}/{name}.img")
        open(f"{work}/{name}.log", "w").close()
        device = "nvme,serial=crash" if name == "nvme0" else "virtio-blk-pci,disable-legacy=off,disable-modern=on"
        drives += ["-blockdev", f"driver=blklogwrites,node-name={name},log-sector-size=512,"
                   f"file.driver=raw,file.file.driver=file,file.file.filename={work}/{name}.img,"
                   f"log.driver=file,log.filename={work}/{name}.log",
                   "-device", f"{device},drive={name}"]
    boot(work, "run filestress /mnt/nvme0 90\nrun filestress /mnt/vda 90\n"
               "sync\nrun filestress /mnt/nvme0 9\nrun filestress /mnt/vda 9\nsync\n", drives)

    failures = 0
    samples = []
    for name in DISKS:
        replayed = checked = 0
        for moment, total, image in crash_images(f"{work}/{name}.base", f"{work}/{name}.log", points, rng):
            path = f"{work}/crash.img"
            with open(path, "wb") as f:
                f.write(image)
            problem = None
            first = tool("e2fsck", "-p", path, ok=None)
            replayed += "recovering journal" in first.stdout
            second = tool("e2fsck", "-fn", path, ok=None)
            if first.returncode > 1 or second.returncode != 0:
                problem = first.stdout + second.stdout
            else:
                n, wrong = check_files(path, f"{work}/files")
                checked += n
                if wrong:
                    problem = f"files not complete: {wrong}"
            if problem:
                failures += 1
                kept = f"{work}/failed-{name}-{moment}.img"
                with open(kept, "wb") as f:
                    f.write(image)
                print(f"{name}: crash after write {moment} of {total}: FAILED, kept as {kept}\n{problem[-1500:]}")
            elif len(samples) < 24:
                samples.append(image)
        print(f"{name}: {points} crashes in {total} writes and flushes, {replayed} journals replayed, {checked} files checked")

    # inos's own recovery: a few of them, as NVMe disks.
    chosen = rng.sample(samples, min(4, len(samples)))
    drives, script = [], ""
    for i, image in enumerate(chosen):
        with open(f"{work}/ours{i}.img", "wb") as f:
            f.write(image)
        drives += ["-drive", f"id=o{i},file={work}/ours{i}.img,format=raw,if=none",
                   "-device", f"nvme,serial=ours{i},drive=o{i}"]
        script += f"run filestress verify /mnt/nvme{i}\nrun filestress /mnt/nvme{i} 3\n"
    text = boot(work, script + "sync\n", drives)
    for i in range(len(chosen)):
        result = tool("e2fsck", "-fn", f"{work}/ours{i}.img", ok=None)
        if result.returncode != 0:
            failures += 1
            print(f"after inos's recovery (ours{i}.img): FAILED\n{result.stdout[-1500:]}")
    print(f"inos: {len(chosen)} crashed disks mounted, {text.count('restored from its journal')} journals replayed")
    if failures:
        sys.exit(f"{failures} crash tests FAILED")
    print("Crash tests passed.")


if __name__ == "__main__":
    main()
