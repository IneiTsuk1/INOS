/* Catalogues: the apps that can be installed (docs/packages.md).

   /etc/app-sources names them, one a line: NAME = PLACE. The place is a
   folder, or an address (https:// or http://HOST/PATH), with packages and a file `index`
   that says what they are. The index and the packages are signed with the
   key NAME, so it does not matter who carries them here.

   `app refresh` fetches the indexes and keeps them in .sources in the user's
   apps folder. What is read here is always such a kept one, checked again. */
#pragma once
#include <time.h>
#include "apps.h"

#define CATALOGUE_SOURCES   "/etc/app-sources"
#define CATALOGUE_INDEX     "index"         /* its name in the place */
#define CATALOGUE_KEPT      ".sources"
#define CATALOGUE_INDEX_MAX (1u << 20)      /* bytes */
#define CATALOGUE_SOURCES_MAX 16

struct catalogue_source {
    char name[32];                  /* also its key's */
    char place[200];
};

/* An app that a catalogue has. In `app` nothing is said about files: no dir,
   program or icon. */
struct catalogue_app {
    struct app_info app;
    struct catalogue_source source;
    int order;                      /* which line of the list that is: the first ones come first */
    uint8_t key[SHA256_SIZE];       /* the source's: it has to sign the package */
    char package[64];               /* the file's name in the place */
    uint64_t size;
    uint8_t sha256[SHA256_SIZE];
};

struct catalogue {
    uint64_t serial;                /* a newer index has a higher one */
    time_t expires;                 /* 0: never */
    struct catalogue_app *apps;     /* `count` of them; free it */
    int count;
};

int catalogue_sources(struct catalogue_source *out, int most);
/* The kept index of a source. */
bool catalogue_kept(const char *source, char *out, size_t size);
/* Read and check an index. NULL, or what is wrong with it. `serial` is right also
   for one that is only out of date. */
const char *catalogue_read(const struct catalogue_source *source, const char *path, struct catalogue *out);
/* What all the kept ones have, by title: a malloc'd array. NULL and 0: nothing. */
struct catalogue_app *catalogue_all(int *count);

/* The newest that may replace this installed app: from a source with the key
   that the installed one was signed with. NULL: there is none. */
const struct catalogue_app *catalogue_update(const struct app_info *installed, const struct catalogue_app *all, int count);
