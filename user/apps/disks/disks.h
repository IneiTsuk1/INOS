/* Disks: the volumes (storage.h), and where they were mounted before. */
#pragma once
#include "libc.h"
#include "storage.h"

#define MOST_VOLUMES 32

/* volumes_list, and remember where they are mounted. */
int volumes_look(struct volume *out, int most);

/* Where to mount it: where it was when we last saw it mounted, or /mnt/NAME.
   Only letters, digits, '/', '.', '-' and '_', so it can go in a command. */
void volume_place(const struct volume *v, char *out, size_t size);
