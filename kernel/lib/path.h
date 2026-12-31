#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define PATH_MAX 128
#define HOME_DIR "/home"            /* where cd with no argument goes */

/* Turn `input` into a full path with no ".", ".." or "//" in it.
   A path that does not start with '/' is taken from `cwd`; "~" means
   HOME_DIR. Writes PATH_MAX bytes at most. False if it is too long. */
bool path_resolve(const char *cwd, const char *input, char *out);

/* Names on other systems' disks: they can be longer than ours (VFS_NAME_MAX).

   How many bytes of a name we show: all, or as many whole characters (UTF-8)
   as fit in a vfs_node with a '\0'. */
size_t name_fits(const char *name, size_t length);

/* Is `wanted` the name `found`, whole or as we show it? So a file whose name was
   cut can be opened by what is left (the first, if there are several). */
bool name_is(const char *wanted, size_t wanted_length, const char *found, size_t found_length);

/* `count` UTF-16 characters (little-endian, as NTFS and exFAT keep names) as
   UTF-8, with a '\0': at most NAME_UTF8_MAX bytes for 255 of them. A half of a
   pair, a '/' and a '\0' become '?'. The length without the '\0'. */
#define NAME_UTF8_MAX (255 * 3 + 1)
size_t name_from_utf16(const uint8_t *text, size_t count, char *out);

/* The way back: at most `most` characters in `out`. How many there are, or -1 if
   there are more or it is not UTF-8. */
int name_to_utf16(const char *name, size_t length, uint16_t *out, int most);

/* `path` without its last name, in `parent` (PATH_MAX bytes). */
void parent_of(const char *path, char *parent);
