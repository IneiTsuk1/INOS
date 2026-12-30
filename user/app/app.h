/* The parts of /bin/app (docs/packages.md). A function that returns a
   `const char *` gives NULL if it worked, or what went wrong. */
#pragma once
#include "libc.h"
#include "apps.h"
#include "catalogue.h"

int complain(const char *what, const char *why);

/* ---- archive.c ---- */
/* Unpack `package` in the folder `into`, which is empty. It must hold one
   folder with everything in it: its name goes in `name`. */
const char *unpack(const char *package, const char *into, char *name, size_t name_size);
int pack(const char *folder, const char *package);

/* ---- fetch.c ---- */
/* Copy `file` in `place` (a folder, or https:// or http://HOST[:PORT]/PATH) to the new
   file `to`: at most `most` bytes. */
const char *fetch(const char *place, const char *file, const char *to, uint64_t most);

/* ---- change.c ----
   Any number of apps installed, replaced and removed as one change: all of it
   happens or nothing, also if the power fails. One at a time for each folder of apps. */
enum change_kind { CHANGE_INSTALL, CHANGE_REPLACE, CHANGE_REMOVE };

#define CHANGE_MOST 32                  /* apps in one change */

struct change {
    char target[128];                   /* the folder of apps */
    char dir[160];                      /* where the new ones are made, on the same disk */
    int lock;
    struct change_item {
        enum change_kind kind;
        char name[APP_NAME_MAX];
    } items[CHANGE_MOST];
    int count;
};

const char *change_begin(struct change *c);
/* Where app `name` has to be before it is added to the change. */
bool change_new_place(const struct change *c, const char *name, char *out, size_t size);
const char *change_add(struct change *c, enum change_kind kind, const char *name);
const char *change_commit(struct change *c);
/* Forget it (not after change_commit). */
void change_cancel(struct change *c);
/* Finish or undo a change that was cut off, if there is one. */
const char *change_recover(void);

/* ---- install.c ---- */
int refresh(void);
int available(void);
/* What a catalogue has under this name. NULL: nothing. */
const struct catalogue_app *offered(const char *name);
int install(char **what, bool unsigned_too);
int upgrade(char **names);
int uninstall(const char *name);
/* What a package or folder is, and who signed it. */
const char *look_into(const char *from, struct app_info *app, enum appsign *result, struct appsign_key *by);
