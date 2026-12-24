/* Work on whole folders: for the file manager, the app installer and others
   that copy, move and delete. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* dir/name, in `out` (PATH_MAX bytes). False (ENAMETOOLONG): it does not fit. */
bool files_join(char *out, const char *dir, const char *name);
/* The same with a name that is not there yet: "notes.txt", "notes (2).txt" ... */
bool files_free_name(char *out, const char *dir, const char *name);

/* How a long job goes, for whoever watches it from another thread. */
struct files_job {
    volatile bool stop;             /* set it to end the job: EINTR */
    volatile uint64_t bytes;        /* copied so far */
    volatile int files;             /* copied or deleted so far */
    char problem[256];              /* the path that the error is about */
};

/* Copy a file, a link, or a folder with all that is in it, to `to`, which
   must not be there. Links stay links. 0, or an error number; what was
   copied by then stays. `job` may be NULL. */
int files_copy(const char *from, const char *to, struct files_job *job);
/* Delete a file, or a folder with all that is in it. The same answers. */
int files_delete(const char *path, struct files_job *job);
/* Rename; or to another disk, copy and then delete. */
int files_move(const char *from, const char *to, struct files_job *job);
/* How much is in it, folders and links not counted. */
void files_measure(const char *path, uint64_t *bytes, int *files, const volatile bool *stop);
/* All the names in a folder in one number, which changes when they do; 0: it
   cannot be read. */
uint32_t files_look(const char *path);
