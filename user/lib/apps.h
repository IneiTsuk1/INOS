/* The programs people start from the desktop: installed apps, and the lists
   of programs of the launcher and the dock. docs/apps.md describes apps.

   An app is a folder in /apps, or in .apps in a user's home directory:

       /apps/texteditor/manifest     what it is: see apps_read
                       /app.elf      the program
                       /icon.bmp     its icon, 96 x 96

   The folder's name is the app's short name. `app run NAME` starts it, with
   the permissions its manifest asks for and no others. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "inos/abi.h"

#define APPS_DIR      "/apps"
#define APPS_OWN_DIR  ".apps"       /* in the home directory */
#define APP_NAME_MAX  24            /* a short name, with its '\0' */
#define APPS_CATALOGUE "/packages"  /* packages that came with the system, not installed */
#define APP_PACKAGE   ".app"        /* how a package's file name ends */

/* What a manifest says, checked. */
struct app_info {
    char name[APP_NAME_MAX];        /* its folder's: letters, digits, '-' and '_' */
    char dir[128];                  /* that folder */
    bool own;                       /* in the user's home, not for everyone */
    char title[24];                 /* "Text Editor" */
    char id[64];                    /* "org.inos.texteditor": no other app has it */
    char version[16];
    char about[96];                 /* one line, or "" */
    char program[192];              /* from the root */
    char icon[192];                 /* the same; or "": the one with its name in /icons */
    char permissions[96];           /* in words, as in the manifest */
    int denied;                     /* what follows from them: DENY_ bits */
    char opens[128];                /* ".txt .md text folder" */
};

/* Read and check the manifest in folder `dir`. NULL, or what is wrong with it. */
const char *apps_read(const char *dir, struct app_info *out);

/* Every installed app, by title: a malloc'd array, and how many. NULL and 0 if there are none.
   One that a user installed hides none of /apps: the name must be new. */
struct app_info *apps_installed(int *count);
bool apps_find(const char *name, struct app_info *out);

/* Run `app WHAT ON` and wait: "info", "install" or "remove". What it said goes
   in `out`. Its exit code, 0 if it worked; or -1. */
int apps_ask(const char *what, const char *on, char *out, size_t size);

/* What a permission is called in a manifest, and in words, for i from 0;
   false after the last. */
bool apps_permission(int i, const char **name, const char **words, int *allows);

/* Does it open this file? 2: it names the file's kind, 1: it opens any text,
   and this is text; 0: no. */
int apps_opens(const struct app_info *app, const char *path);
/* The best app for a file or folder. False: there is none. */
bool apps_for_file(const char *path, struct app_info *out);

/* ---- The lists of the launcher and the dock ----
   One program a line:
       Label = program arguments
       name
   The second is an installed app. A program without a '/' in its name is in
   /bin. Its icon is the one with its name. Lines that start with '#' are
   comments. */
struct app {
    char label[24];
    char command[96];               /* the program's path and its arguments */
    char icon[32];
};

/* Read a list: how many, at most `most`. Programs that are not there are
   left out. No such file: 0. */
int apps_load(const char *file, struct app *apps, int most);
/* Put the installed apps after the `count` in the array, and give the new
   count. One that is there already (by its icon) is not put there twice. */
int apps_add_installed(struct app *apps, int count, int most);
