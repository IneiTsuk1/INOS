/* Making a new file system, as mke2fs -t ext3 makes one: 4 KiB blocks, and a journal if
   there is room for it. Everybody may make files in its root directory, as in /tmp: it
   is a disk to keep files on. What was on the disk is lost. For /bin/mkfs and
   /bin/cryptdisk. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define MKEXT_LABEL_MOST 16

/* `sectors`: of the disk, 512 bytes each. `write` gets whole blocks, never in between.
   `label`: "inos-data" makes it a disk that INOS may change (docs/storage.md). `now`:
   the time; `random`: 32 random bytes. NULL if it went well, or what is wrong. */
const char *mkext(uint64_t sectors, bool (*write)(void *context, uint64_t sector, uint32_t count, const void *data),
                  void *context, const char *label, uint32_t now, const uint8_t random[32]);
