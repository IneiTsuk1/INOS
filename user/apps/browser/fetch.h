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
    bool guessed;                       /* nobody typed "https": http will do if there is none */
    bool part;                          /* a picture of a page: safe, if the page is */
    volatile size_t got;                /* so far */
    volatile bool stop, ended;
    pthread_t thread;
    struct fetch *next;
};

enum {
    FETCH_WEB = 1,                      /* do not open files, also not when a server sends us there */
    FETCH_GUESSED = 2,                  /* the address is https only because url_typed said so */
    FETCH_PART = 4,                     /* it is part of a page */
};

/* Start. `limit`: at most so many bytes. `how`: FETCH_ bits. NULL: it could
   not start. */
struct fetch *fetch_start(const char *url, size_t limit, int how);
bool fetch_ended(const struct fetch *f);
/* Forget it, whether it ended or not. */
void fetch_drop(struct fetch *f);
