/* The file manager. main.c has the window and what the user does in it;
   jobs.c copies, moves and deletes in the background; trash.c keeps what was
   deleted; open.c starts what a file is opened with. */
#pragma once
#include "libc.h"
#include "apps.h"
#include "dialog.h"
#include "files.h"
#include "ui.h"

/* ---- jobs.c ----
   Each shows how far it is if it takes a while, says what went wrong, and
   returns when it is done. True if all of it was done. */

/* Copy or move these paths (`count`, from the root) into the folder `to`. It
   asks before anything there is replaced. */
bool job_transfer(struct ui *ui, char *const *paths, int count, const char *to, bool move);
bool job_delete(struct ui *ui, char *const *paths, int count);
/* How much is in all of these. False: the user did not want to wait. */
bool job_measure(struct ui *ui, char *const *paths, int count, uint64_t *bytes, int *files);
/* A name that is free in `dir`: "notes.txt", "notes (2).txt" ... as a whole path. */
bool free_name(char *out, const char *dir, const char *name);

/* ---- trash.c ---- */

/* Where deleted files are, made when it is not there; "" if it cannot be. */
const char *trash_dir(void);
bool in_trash(const char *dir);         /* is this the trash, or in it? */
/* False if some could not go there, such as those on another disk: they are
   where they were, and `left` says how many. */
bool trash_put(char *const *paths, int count, bool *stayed, int *left);
/* Back to where it was. An error number, or 0. */
int trash_restore(const char *path);
void trash_forget(const char *path);    /* it is deleted for ever */

/* ---- open.c ---- */

void open_path(struct ui *ui, const char *path);        /* with the best app */
void open_with(const char *app, const char *path);      /* with this one (its short name) */
void open_terminal(const char *dir);
void open_window(const char *dir);                      /* another one of ours */

/* "12 KB" */
void size_text(char *out, size_t size, uint64_t bytes);
