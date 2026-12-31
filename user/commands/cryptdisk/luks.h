/* LUKS, the format of encrypted disks on Linux, versions 1 and 2. At the start of the
   disk is a header; behind it, for each passphrase, the disk's key, encrypted with a
   key that only that passphrase gives. Then comes the data (docs/storage.md).

   This reads and makes headers, and knows no disks: `transfer` gets at one. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct luks_disk {
    void *context;
    uint64_t sectors;                   /* of 512 bytes */
    bool (*transfer)(void *context, bool write, uint64_t sector, uint32_t count, void *buffer);
};

#define LUKS_KEY_MOST 64

/* What crypt_open needs to know (struct disk_crypt). */
struct luks_opened {
    uint64_t start, sectors, first;
    uint32_t sector_size;
    size_t key_bytes;
    uint8_t key[LUKS_KEY_MOST];
};

/* All of these: NULL if it went well, or what is wrong, in words. */

extern const char luks_wrong[];         /* it is not that passphrase */

const char *luks_open(const struct luks_disk *disk, const char *passphrase, struct luks_opened *out);

/* Make a new header, with a new random key: what was on the disk is lost. Finding the
   key again will take `kib` KiB of memory. */
const char *luks_format(const struct luks_disk *disk, const char *passphrase, uint32_t kib, struct luks_opened *out);
