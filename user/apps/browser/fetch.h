/* Getting what is at an address, in a thread of its own. */
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "url.h"

struct fetch {
    /* The program's: read them once fetch_ended says so. */
    char url[URL_MAX];                  /* where it was in the end, after being sent on */
    char type[64];                      /* "text/html", in small letters */
    bool latin;                         /* the server says that it is in Windows-1252 */
    int status;                         /* 200, 404 ... ; 0 for a file */
    uint8_t *data;
    size_t length;
    char problem[200];                  /* "": it is there */
    /* The thread's. */
    size_t limit, room;
    bool web;                           /* asked for by a page: only from the web */
    volatile size_t got;                /* so far */
    volatile bool stop, ended;
    pthread_t thread;
    struct fetch *next;
};

/* Start. `limit`: at most so many bytes. `web`: do not open files, also not
   when a server sends us there. NULL: it could not start. */
struct fetch *fetch_start(const char *url, size_t limit, bool web);
bool fetch_ended(const struct fetch *f);
/* Forget it, whether it ended or not. */
void fetch_drop(struct fetch *f);
