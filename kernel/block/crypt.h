#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct blockdev;

/* Encrypted disks: an open one is a disk of its own ("crypt0"), which file systems
   and the block cache use like any other. What is written to it goes to the disk
   under it encrypted, and only that: AES in XTS mode, numbered from the start of the
   data in 512-byte sectors ("aes-xts-plain64"), as LUKS disks have it.

   This only knows keys. Where the key comes from, which is what LUKS is about, is
   /bin/cryptdisk's business (user/commands/cryptdisk). storage.c decides who may open what. */

#define CRYPT_MAX_KEY 64

struct crypt_setup {
    uint64_t start, sectors;        /* the encrypted part of the disk, in 512-byte sectors */
    uint64_t first;                 /* the number of its first sector, for the tweak: mostly 0 */
    uint32_t sector_size;           /* what is encrypted in one go: 512 to 4096 bytes */
    bool read_only;
    size_t key_bytes;               /* 32 or 64: AES-128 or AES-256 */
    uint8_t key[CRYPT_MAX_KEY];
};

/* Open part of `under` (a disk or a partition of one). The new disk is in *out.
   0, or -EINVAL for a setup that cannot be, -ENOSPC, -ENOMEM. */
int crypt_open(struct blockdev *under, const struct crypt_setup *setup, struct blockdev **out);

/* Take an open one away and forget its key. Nothing on it is mounted any more. */
void crypt_close(struct blockdev *d);

/* What `d` is the open form of, or NULL if it is no encrypted disk. */
struct blockdev *crypt_under(const struct blockdev *d);
