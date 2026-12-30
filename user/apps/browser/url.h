/* Addresses of pages: https://HOST[:PORT]/PATH, http://HOST[:PORT]/PATH, file:///PATH and about:NAME. */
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

/* What a person typed: "/www/x.html" is a file, "example.com/page" is https.
   With a port, a number for a name, or this computer's own name it is http.
   *guessed: https was our idea. */
bool url_typed(const char *text, char out[URL_MAX], bool *guessed);

/* The same address with another scheme, and no port. False if it is too long. */
bool url_with_scheme(const char *address, const char *scheme, char out[URL_MAX]);

int url_usual_port(const char *scheme);
