#!/usr/bin/env python3
"""Make the image of a USB stick that starts inos on a PC (make usb.img).

    make_usb_image.py OUT KERNEL MEMORY_ROOT STICK_ROOT LIMINE_FOLDER

It has two partitions:
  1  FAT32, which firmware can read, and so can every other system: Limine for a
     BIOS, for 64-bit and for 32-bit UEFI, the kernel, and MEMORY_ROOT, the copy of
     the root file system that runs from memory (docs/real-pc.md). Its label is
     INOS-DATA, so inos has it at /fat and writes its report there.
  2  STICK_ROOT, the root file system (ext2), which inos starts from.
The table is an MBR, as on sticks that install Windows: every firmware knows it.
Needs mkfs.fat, mmd and mcopy."""
import os
import subprocess
import sys

import make_disk

MIB = 1 << 20
SECTORS = MIB // 512
FAT_MIB = 128
FAT_TYPE, LINUX_TYPE = 0x0C, 0x83


def run(*command):
    subprocess.run(command, check=True, stdout=subprocess.DEVNULL, env=dict(os.environ, MTOOLS_SKIP_CHECK="1"))


def make_fat(path, kernel, memory_root, limine):
    here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "usb")
    with open(path, "wb") as f:
        f.truncate(FAT_MIB * MIB)
    # -h: where the partition starts, which a BIOS may want to know.
    run("mkfs.fat", "-F", "32", "-s", "2", "-h", str(SECTORS), "-n", "INOS-DATA", path)
    run("mmd", "-i", path, "::/EFI", "::/EFI/BOOT", "::/boot", "::/boot/limine")
    for source, to in (
            (os.path.join(limine, "BOOTX64.EFI"), "::/EFI/BOOT/BOOTX64.EFI"),
            (os.path.join(limine, "BOOTIA32.EFI"), "::/EFI/BOOT/BOOTIA32.EFI"),
            (os.path.join(limine, "limine-bios.sys"), "::/boot/limine/limine-bios.sys"),
            (os.path.join(here, "limine.conf"), "::/boot/limine/limine.conf"),
            (os.path.join(here, "READ-ME.txt"), "::/READ-ME.txt"),
            (kernel, "::/boot/kernel"),
            (memory_root, "::/boot/root.img")):
        run("mcopy", "-i", path, source, to)


def main():
    if len(sys.argv) != 6:
        sys.exit(__doc__)
    out, kernel, memory_root, stick_root, limine = sys.argv[1:]
    fat = out + ".fat"
    make_fat(fat, kernel, memory_root, limine)
    root_sectors = os.path.getsize(stick_root) // 512
    first_root = (1 + FAT_MIB) * SECTORS
    table = make_disk.mbr(first_root + root_sectors, [
        (FAT_TYPE, SECTORS, FAT_MIB * SECTORS), (LINUX_TYPE, first_root, root_sectors)])
    table[440:444] = os.urandom(4)                  # which disk it is
    table[446] = 0x80                               # "active": some BIOSes start from no other
    try:
        with open(out, "wb") as f:
            f.truncate((first_root + root_sectors) * 512)
            f.write(table)
            for lba, source in ((SECTORS, fat), (first_root, stick_root)):
                f.seek(lba * 512)
                with open(source, "rb") as part:
                    while chunk := part.read(4 * MIB):
                        f.write(chunk)
        run(os.path.join(limine, "limine"), "bios-install", out)
    except BaseException:
        os.path.exists(out) and os.remove(out)      # no half image for make
        raise
    finally:
        os.remove(fat)


if __name__ == "__main__":
    main()
