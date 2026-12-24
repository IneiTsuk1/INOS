/* The file manager. main.c has the window and what the user does in it;
   jobs.c copies, moves and deletes in the background; open.c starts what a file
   is opened with. */
#pragma once
#include "libc.h"
#include "apps.h"
#include "dialog.h"
#include "files.h"
#include "trash.h"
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

/* ---- open.c ---- */

void open_path(struct ui *ui, const char *path);        /* with the best app */
void open_with(const char *app, const char *path);      /* with this one (its short name) */
void open_terminal(const char *dir);
void open_window(const char *dir);                      /* another one of ours */

/* "12 KB" */
void size_text(char *out, size_t size, uint64_t bytes);
