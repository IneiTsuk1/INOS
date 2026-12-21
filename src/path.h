#pragma once
#include <stdbool.h>
#include <stddef.h>

#define PATH_MAX 128
#define HOME_DIR "/home"            /* where cd with no argument goes */

/* Turn `input` into a full path with no ".", ".." or "//" in it.
   A path that does not start with '/' is taken from `cwd`; "~" means
   HOME_DIR. Writes PATH_MAX bytes at most. False if it is too long. */
bool path_resolve(const char *cwd, const char *input, char *out);
