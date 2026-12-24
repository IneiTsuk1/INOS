/* Addresses of pages: http://HOST[:PORT]/PATH, file:///PATH and about:NAME. */
#pragma once
#include <stdbool.h>
#include <stddef.h>

#define URL_MAX 1024

struct url {
    char scheme[12];                    /* in small letters, without the ':' */
    char host[256];                     /* "" if there is none */
    int port;
    const char *path;                   /* in the address: from its '/' on */
};

/* Take an address apart. False if it is not one: it has no scheme, or a
   host with letters that no host has. */
bool url_parse(const char *address, struct url *out);

/* Where `link` on the page `base` goes: a whole address in `out`. Parts
   after a '#' are kept. Letters that may not be in an address, as spaces and
   line ends, are written as %XX. False if it is too long, or not an address. */
bool url_join(const char *base, const char *link, char out[URL_MAX]);

/* What a person typed: "example.com/page" is http, "/www/x.html" a file. */
bool url_typed(const char *text, char out[URL_MAX]);
