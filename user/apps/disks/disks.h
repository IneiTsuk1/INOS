/* Disks: what /proc/volumes says about the disks, their partitions and where
   they are mounted. */
#pragma once
#include "libc.h"
#include "sys/statvfs.h"

#define MOST_VOLUMES 32
#define NAME_ROOM    16

/* A disk, or a partition of one. */
struct volume {
    char name[NAME_ROOM];               /* "sda1" */
    char whole[NAME_ROOM];              /* the disk that it is a part of, or "" */
    char model[44];
    unsigned long kb;
    bool read_only;
    unsigned long failed;               /* transfers, of the whole disk */
    int parts;                          /* a disk with partitions: how many */
    bool mounted;
    char path[64], type[NAME_ROOM];     /* where, and which file system */
    bool counted;                       /* these two are known: */
    uint64_t used, room;                /* bytes */
};

/* How many there are; -1: /proc/volumes is not there. */
int volumes_look(struct volume *out, int most);

/* "USB disk, part 1" */
void volume_title(const struct volume *v, char *out, size_t size);

/* Where to mount it: where it was when we last saw it mounted, or /mnt/NAME.
   Only letters, digits, '/', '.', '-' and '_', so it can go in a command. */
void volume_place(const struct volume *v, char *out, size_t size);
