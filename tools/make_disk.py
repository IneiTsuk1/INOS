#!/usr/bin/env python3
"""Make a disk image for the storage self-test (make test).

    make_disk.py OUT SIZE_MIB TABLE [FS_IMAGE [SECTOR_BYTES]]

TABLE is mbr, gpt or none. With mbr or gpt, the disk gets one partition
that starts at 1 MiB and runs to the end (GPT: to the
backup table), and FS_IMAGE (a file system made by mke2fs or mkfs.fat)
is copied into it. With none, FS_IMAGE is copied to sector 0. The tables
count in sectors of SECTOR_BYTES: 512, or 4096 for a disk with such.
Only the standard library is used."""
import struct
import sys
import uuid
import zlib

SECTOR = 512
START = 2048                                          # 1 MiB, in sectors


def mbr(total, entries):
    """A master boot record: 4 entries of (type, first, count)."""
    sector = bytearray(512)
    for i, (kind, first, count) in enumerate(entries):
        sector[446 + 16 * i:446 + 16 * (i + 1)] = struct.pack(
            "<B3sB3sII", 0, b"\xff\xff\xfe", kind, b"\xff\xff\xfe", first, count)
    sector[510:512] = b"\x55\xaa"
    return sector


def gpt(total, first, last):
    """A protective MBR, the GPT header and table, and the backup copies."""
    linux = uuid.UUID("0fc63daf-8483-4772-8e79-3d69d8477de4").bytes_le
    entry = struct.pack("<16s16sQQQ72s", linux, uuid.uuid4().bytes_le, first, last, 0,
                        "inos".encode("utf-16-le").ljust(72, b"\0"))
    table = entry.ljust(128 * 128, b"\0")             # 128 entries of 128 bytes
    table_sectors = len(table) // SECTOR

    def header(current, backup, entries_lba):
        h = struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, 0, 0,
                        current, backup, START, total - table_sectors - 2,
                        uuid.uuid4().bytes_le, entries_lba, 128, 128, zlib.crc32(table))
        h = h[:16] + struct.pack("<I", zlib.crc32(h)) + h[20:]
        return h.ljust(SECTOR, b"\0")

    protective = mbr(total, [(0xEE, 1, min(total - 1, 0xFFFFFFFF))])
    primary = header(1, total - 1, 2)
    backup = header(total - 1, 1, total - 1 - table_sectors)
    return [(0, protective), (1, primary), (2, table),
            (total - 1 - table_sectors, table), (total - 1, backup)]


def main():
    global SECTOR, START
    if len(sys.argv) > 5:
        SECTOR = int(sys.argv[5])
        START = 1024 * 1024 // SECTOR
    out, size, kind = sys.argv[1], int(sys.argv[2]), sys.argv[3]
    image = open(sys.argv[4], "rb").read() if len(sys.argv) > 4 else b""
    total = size * 1024 * 1024 // SECTOR
    writes = []
    if kind == "mbr":
        writes.append((0, mbr(total, [(0x83, START, total - START)])))
        writes.append((START, image))
    elif kind == "gpt":
        writes += gpt(total, START, total - 2 - 128 * 128 // SECTOR)
        writes.append((START, image))
    elif kind == "none":
        writes.append((0, image))
    else:
        sys.exit("make_disk.py: the table must be mbr, gpt or none")
    with open(out, "wb") as f:
        f.truncate(total * SECTOR)
        for lba, data in writes:
            f.seek(lba * SECTOR)
            f.write(data)


if __name__ == "__main__":
    main()
