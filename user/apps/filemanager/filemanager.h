/* The file manager. main.c has the window and what the user does in it; bars.c
   draws the tabs, the address and the titles of the columns; pane.c the details at the right;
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
/* "Folder", "Text file", "PNG picture" ... by its name, and what stat says. */
struct stat;
void kind_text(char *out, size_t size, const char *name, const struct stat *st);

/* ---- bars.c ----
   Each part is a drawing of its own. After its `_show`, ui_redraw; its `_at` says
   what a click `x` pixels from its left edge is on. */

enum { SORT_NAME, SORT_DATE, SORT_KIND, SORT_SIZE, SORTS };
extern const char *const sort_names[SORTS];

#define TABS_MOST 12
#define NOTE_W    134                   /* a column beside the names */

extern struct ui_widget tab_strip, crumbs, heads;

void tabs_show(const char *const *titles, int count, int chosen);
/* A tab, `close`: its cross; `count`: the plus after them; or -1. */
int tabs_at(int x, bool *close);

/* Which tab one that is let go there would be, from 0 to as many as there are. */
int tabs_drop_at(int x);

/* The address `dir`, whose first `root` bytes are called `label`. */
void crumbs_show(const char *dir, size_t root, const char *label, const char *icon);
/* How many bytes of the address are up to there; 0: beside the names. */
size_t crumbs_at(int x);

/* The titles over the columns of `list`, and a mark at the one it is sorted by.
   They look at these at every drawing. */
void heads_show(const struct ui_widget *list, const int *order, const bool *backwards, const int *columns);
int heads_at(int x);                    /* SORT_..., or -1 */

void draw_line(struct canvas *c, const struct ui_widget *w);    /* between two parts of the window */

/* ---- pane.c ---- */

extern struct ui_widget pane;
/* It is about this file or folder, called `name` (NULL: as in its path); `chosen`
   more than 1: about so many. */
void pane_show(const char *path, const char *name, int chosen);
