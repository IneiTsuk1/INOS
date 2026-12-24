/* The trash: .trash in the user's home directory. For the file manager and the
   icons on the desktop. */
#pragma once
#include <stdbool.h>

/* Where deleted files are, made when it is not there; "" if it cannot be. */
const char *trash_dir(void);
bool in_trash(const char *dir);         /* is this the trash, or in it? */
/* False if some could not go there, such as those on another disk: they are
   where they were, and `left` says how many. */
bool trash_put(char *const *paths, int count, bool *stayed, int *left);
/* Back to where it was. An error number, or 0. */
int trash_restore(const char *path);
void trash_forget(const char *path);    /* it is deleted for ever */
