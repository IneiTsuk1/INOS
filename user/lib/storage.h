/* The disks, their partitions, and where they are mounted (docs/app-api.md). Any
   program may ask. Mounting is mount and umount (inos.h), for root. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VOLUME_NAME 16

/* A disk, or a partition of one. */
struct volume {
    char name[VOLUME_NAME];         /* "sda1" */
    char whole[VOLUME_NAME];        /* the disk that it is a part of, or "" */
    char model[44];
    unsigned long kb;
    bool read_only;
    unsigned long failed;           /* transfers, of the whole disk */
    int parts;                      /* a disk with partitions: how many */
    char holds[8];                  /* "ext4", "ntfs", "luks" (encrypted) ...; "" if INOS does not know */
    bool ours;                      /* it is marked as INOS's: INOS changes it without being asked */
    char under[VOLUME_NAME];        /* an unlocked disk: the encrypted one that it is in; or "" */
    bool can_change;                /* mounted to be read, but INOS could change it (mount_flags) */
    bool mounted;
    char path[64], type[VOLUME_NAME];   /* where, and which file system */
    bool counted;                   /* these two are known: */
    uint64_t used, room;            /* bytes */
};

/* Disks come before their partitions. How many are in `out`, which has room for
   `most`; or -1. To hear of a stick that is plugged in: devices_watch (device.h).
   How full the disk with a certain file is: statvfs (sys/statvfs.h). */
int volumes_list(struct volume *out, int most);

/* Is the disk `name` mounted or unlocked, or a partition of it, or the disk that it is
   a part of? `all`: what volumes_list gave. Then nothing can be written to it. */
bool volume_in_use(const struct volume *all, int count, const char *name);

/* In words: "USB disk, part 1" */
void volume_title(const struct volume *v, char *out, size_t size);
