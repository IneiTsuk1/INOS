#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* What an app may do is in the manifest in its folder (docs/apps.md). The
   kernel reads it itself each time a program from an app's folder starts, so
   the limits hold whoever starts it: `app run`, the desktop, a shell, or
   another program with its path. A manifest only ever takes rights away. */

struct vfs_node;

/* Find the program at `path` (a whole path), as vfs_find does, and what its
   app must do without (DENY_ bits): 0 for a program that is not in an app's
   folder. */
bool manifest_find_program(const char *path, struct vfs_node *file, uint32_t *denied);

/* The folder of the app that the file at `path` belongs to: how many of its
   characters name it. 0 if it is in none. */
size_t manifest_folder(const char *path);

/* What the text of a manifest does not ask for. */
uint32_t manifest_denied(const char *text, size_t length);
