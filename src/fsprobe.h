#pragma once
#include <stdbool.h>

struct blockdev;

/* What a disk or partition holds, and whose it is, found out by only reading it.

   INOS writes by itself only to what is marked as its own. The mark is the file
   system's label (its volume name), which every system shows and can set:
     inos-root   on ext2 or ext3: INOS starts from it
     inos-data   on any file system: files that INOS may change
   Capitals make no difference: FAT has only those. */
enum fs_mark { MARK_NONE, MARK_DATA, MARK_ROOT };

struct fs_identity {
    char type[8];                   /* "ext2", "ext3", "ext4", "fat32", "ntfs", "exfat", "luks" */
    char label[40];                 /* "" if it has none; a ? for what is not plain */
    enum fs_mark mark;
};

/* False if it holds nothing that we know. */
bool fs_identify(struct blockdev *d, struct fs_identity *out);
