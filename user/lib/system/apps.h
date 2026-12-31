/* The programs people start from the desktop: installed apps, and the lists
   of programs of the launcher and the dock. docs/apps.md describes apps.

   An app is a folder in /apps, or in .apps in a user's home directory:

       /apps/texteditor/manifest     what it is: see apps_read
                       /app.elf      the program
                       /icon.bmp     its icon, 96 x 96

   The folder's name is the app's short name. `app run NAME` starts it. The
   kernel gives it the permissions its manifest asks for and no others, also
   when something else starts it. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "inos/abi.h"
#include "inos/permissions.h"
#include "appsign.h"

#define APP_NAME_MAX  24            /* a short name, with its '\0' */
#define APPS_SIGNER   ".signer"     /* in an app's folder: whose key it was installed with */
#define APPS_SYSTEM   "inos"        /* in `needs`: the system itself, by the version of its ABI */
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
    char needs[128];                /* other apps: "org.inos.base 1.2, org.inos.other" */
};

/* Read and check the manifest in folder `dir`. NULL, or what is wrong with it. */
const char *apps_read(const char *dir, struct app_info *out);

/* Every installed app, by title: a malloc'd array, and how many. NULL and 0 if there are none.
   One that a user installed hides none of /apps: the name must be new. */
struct app_info *apps_installed(int *count);
bool apps_find(const char *name, struct app_info *out);

/* The folder where this user installs: /apps for root, else .apps at home. */
bool apps_target(char *out, size_t size);

/* Run `app` with these words (up to 6, then NULL) and wait. What it said goes in
   `out`. Its exit code, 0 if it worked; or -1. */
int apps_ask(const char *const words[], char *out, size_t size);

/* What an app is and may do, for people: some lines. And who signed it. */
void apps_describe(const struct app_info *app, char *out, size_t size);
void apps_describe_signer(enum appsign result, const struct appsign_key *by, char *out, size_t size);
/* Whose key it was installed with: the id. False: it was not signed. */
bool apps_signer(const struct app_info *app, uint8_t id[SHA256_SIZE]);

/* Below 0, 0, or above 0: a is older than b, the same, or newer. */
int apps_compare_versions(const char *a, const char *b);
/* The next in a list of what an app needs: 1, 0 after the last, or -1 if it is
   not such a list. No version ("") means that any will do. */
struct app_need { char id[64], version[16]; };
int apps_next_need(const char **list, struct app_need *out);
/* Is this system new enough, for a need of APPS_SYSTEM? */
bool apps_system_has(const struct app_need *need);

/* The parts of apps_read, for other files that say the same of an app
   (catalogue.h): split a line at its '=', take what one says, and check all of it.
   NULL, or what is wrong. */
bool apps_split(char *line, char **key, char **value);
const char *apps_take(struct app_info *app, const char *key, const char *value);
const char *apps_check(struct app_info *app);

/* What a permission is called in a manifest, and in words, for i from 0;
   false after the last. */
bool apps_permission(int i, const char **name, const char **words, int *allows);

/* Does it open this file? 2: it names the file's kind, 1: it opens any text,
   and this is text; 0: no. */
int apps_opens(const struct app_info *app, const char *path);

/* ---- Which app opens what ----
   The user's choices are in .defaults in their home directory, and everyone's in
   /etc/defaults: lines such as ".html = texteditor", with a kind of file and an app's
   short name. A kind is an ending, in small letters; "text" for text whose ending no
   app names; or "folder". Without a choice, or if that app is not there, it is the
   first app by title that names the ending, and then the first that opens text. */
#define APP_KIND_MAX 24

/* What kind it is, or "" if there can be no choice for it. */
void apps_kind(const char *path, char out[APP_KIND_MAX]);
/* All the kinds that these apps name: "folder", "text" and then the endings, in order. */
int apps_kinds(const struct app_info *all, int count, char (*out)[APP_KIND_MAX], int most);
bool apps_names_kind(const struct app_info *app, const char *kind);
/* The user's choice. False: there is none, or it is not installed. */
bool apps_chosen(const char *kind, struct app_info *out);
/* Change it; NULL: no choice. 0, or -1 (errno). */
int apps_choose(const char *kind, const char *name);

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
