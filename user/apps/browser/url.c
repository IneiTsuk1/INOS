#include "libc.h"
#include "url.h"

/* The length of "http" in "http:...", or 0. */
static size_t scheme_of(const char *text) {
    size_t n = 0;
    if (!isalpha((unsigned char)text[0])) return 0;
    while (isalnum((unsigned char)text[n]) || text[n] == '+' || text[n] == '-' || text[n] == '.') n++;
    return text[n] == ':' ? n : 0;
}

int url_usual_port(const char *scheme) {
    return strcmp(scheme, "https") == 0 ? 443 : 80;
}

bool url_parse(const char *address, struct url *out) {
    size_t n = scheme_of(address);
    *out = (struct url){ .port = 0 };
    if (n == 0 || n >= sizeof(out->scheme)) return false;
    for (size_t i = 0; i < n; i++) out->scheme[i] = (char)tolower((unsigned char)address[i]);
    out->port = url_usual_port(out->scheme);
    const char *at = address + n + 1;
    if (at[0] == '/' && at[1] == '/') {
        at += 2;
        size_t length = strcspn(at, "/?#"), name = 0;
        while (name < length && (isalnum((unsigned char)at[name]) || at[name] == '.' || at[name] == '-' || at[name] == '_')) name++;
        if (name >= sizeof(out->host)) return false;
        memcpy(out->host, at, name);
        if (name < length) {                    /* a port, or something that is not a name: such as user@host */
            char *end;
            if (at[name] != ':') return false;
            if (length > name + 1) {
                long port = isdigit((unsigned char)at[name + 1]) ? strtol(at + name + 1, &end, 10) : 0;
                if (port < 1 || port > 65535 || end != at + length) return false;
                out->port = (int)port;
            }
        }
        at += length;
    }
    if (strncmp(out->scheme, "http", 4) == 0 && out->host[0] == '\0') return false;
    out->path = at;
    return true;
}

/* Add `n` letters; false if there is no room. */
static bool put(char out[URL_MAX], const char *text, size_t n) {
    size_t at = strlen(out);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)text[i];
        bool plain = c > ' ' && c < 127 && !strchr("\"<>\\^`{|}", c);
        if (at + (plain ? 1 : 3) >= URL_MAX) {
            out[at] = '\0';
            return false;
        }
        if (plain) out[at++] = (char)c;
        else at += (size_t)snprintf(out + at, 4, "%%%02X", c);
        out[at] = '\0';
    }
    return true;
}

/* Take out "." and "..", up to '?' or '#'. `path` starts with '/'. */
static void tidy(char *path) {
    size_t end = strcspn(path, "?#"), to = 0;
    for (size_t at = 0; at < end; ) {           /* one part, with the '/' before it */
        size_t n = 1;
        while (at + n < end && path[at + n] != '/') n++;
        bool last = at + n >= end;
        if (n == 2 && path[at + 1] == '.') {
            if (last) path[to++] = '/';
        } else if (n == 3 && path[at + 1] == '.' && path[at + 2] == '.') {
            while (to > 0 && path[--to] != '/') { }
            if (last) path[to++] = '/';
        } else {
            memmove(path + to, path + at, n);
            to += n;
        }
        at += n;
    }
    memmove(path + to, path + end, strlen(path + end) + 1);
}

bool url_join(const char *base, const char *link, char out[URL_MAX]) {
    struct url from, all;
    out[0] = '\0';
    while (*link && (unsigned char)*link <= ' ') link++;
    size_t n = strlen(link);
    while (n > 0 && (unsigned char)link[n - 1] <= ' ') n--;
    if (scheme_of(link) == 0) {
        if (!url_parse(base, &from)) return false;
        const char *path = from.path;
        size_t head = (size_t)(path - base), whole = strcspn(path, "#"), dir = strcspn(path, "?#");
        if (n >= 2 && link[0] == '/' && link[1] == '/') head = strlen(from.scheme) + 1;
        bool ok = put(out, base, head);
        if (n == 0 || link[0] == '#') ok = ok && put(out, path, whole);
        else if (link[0] == '?') ok = ok && put(out, path, dir);
        else if (link[0] != '/') {
            while (dir > 0 && path[dir - 1] != '/') dir--;
            ok = ok && (dir > 0 ? put(out, path, dir) : put(out, "/", 1));
        }
        if (!ok) return false;
    }
    if (!put(out, link, n) || !url_parse(out, &all)) return false;
    if (all.host[0] == '\0' && strcmp(all.scheme, "file") != 0) return true;
    char *path = out + (all.path - out);
    if (*path != '/') {                         /* "http://host" and "http://host?x" */
        size_t left = strlen(path);
        if (strlen(out) + 2 > URL_MAX) return false;
        memmove(path + 1, path, left + 1);
        *path = '/';
    }
    tidy(path);
    return true;
}

bool url_with_scheme(const char *address, const char *scheme, char out[URL_MAX]) {
    struct url url;
    return url_parse(address, &url) && snprintf(out, URL_MAX, "%s://%s%s", scheme, url.host, url.path) < URL_MAX;
}

/* Is "HOST/PATH" somewhere that has a certificate? Not with a port of its
   own, nor by number, nor on this computer. */
static bool may_be_safe(const char *text) {
    size_t n = strcspn(text, "/?#"), digits = strspn(text, "0123456789.");
    if (memchr(text, ':', n) || digits >= n) return false;
    return n != 9 || strncasecmp(text, "localhost", 9) != 0;
}

bool url_typed(const char *text, char out[URL_MAX], bool *guessed) {
    char whole[URL_MAX];
    while (*text == ' ') text++;
    size_t scheme = scheme_of(text);
    /* "localhost:8080" is a host and a port, not a scheme. */
    if (scheme && isdigit((unsigned char)text[scheme + 1])) scheme = 0;
    if (*text == '\0') return false;
    *guessed = !scheme && text[0] != '/' && may_be_safe(text);
    if (snprintf(whole, sizeof(whole), "%s%s", scheme ? "" : text[0] == '/' ? "file://" : *guessed ? "https://" : "http://", text) >= (int)sizeof(whole)) return false;
    return url_join(whole, whole, out);
}
