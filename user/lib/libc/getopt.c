/* getopt (unistd.h) and fnmatch (fnmatch.h). */
#include "libc.h"
#include "fnmatch.h"

char *optarg;
int optind = 1, opterr = 1, optopt;
static int next_char;               /* where we are inside "-abc" */

int getopt(int argc, char *const argv[], const char *options) {
    if (optind == 0) optind = 1, next_char = 0;   /* optind = 0 starts again */
    optarg = NULL;
    if (next_char == 0) {
        if (optind >= argc || argv[optind][0] != '-' || argv[optind][1] == '\0') return -1;
        if (strcmp(argv[optind], "--") == 0) {
            optind++;
            return -1;
        }
        next_char = 1;
    }
    const char *word = argv[optind];
    char c = word[next_char++];
    bool quiet = options[0] == ':';
    const char *at = c == ':' ? NULL : strchr(options, c);
    if (at == NULL) {
        optopt = c;
        if (opterr && !quiet) fprintf(stderr, "%s: unknown option -%c\n", argv[0], c);
        if (word[next_char] == '\0') optind++, next_char = 0;
        return '?';
    }
    if (at[1] == ':') {
        if (word[next_char]) {
            optarg = (char *)word + next_char;       /* -n5 */
        } else if (optind + 1 < argc) {
            optarg = argv[++optind];                  /* -n 5 */
        } else {
            optopt = c;
            optind++;
            next_char = 0;
            if (opterr && !quiet) fprintf(stderr, "%s: -%c needs a value\n", argv[0], c);
            return quiet ? ':' : '?';
        }
        optind++;
        next_char = 0;
        return c;
    }
    if (word[next_char] == '\0') optind++, next_char = 0;
    return c;
}

/* [...] at p (after the '['): does c fit? *end is set past the ']'. */
static bool bracket(const char *p, char c, const char **end) {
    bool invert = *p == '!' || *p == '^';
    if (invert) p++;
    bool found = false;
    const char *start = p;
    for (; *p && (*p != ']' || p == start); p++) {
        char low = *p, high = *p;
        if (p[1] == '-' && p[2] && p[2] != ']') {
            high = p[2];
            p += 2;
        }
        if (c >= low && c <= high) found = true;
    }
    if (*p != ']') {                            /* no closing ']': a plain '[' */
        *end = NULL;
        return false;
    }
    *end = p + 1;
    return found != invert;
}

int fnmatch(const char *pattern, const char *name, int flags) {
    const char *star = NULL, *star_name = NULL;
    const char *p = pattern, *n = name;
    while (*n) {
        bool leading_dot = *n == '.' && (flags & FNM_PERIOD) &&
                           (n == name || ((flags & FNM_PATHNAME) && n[-1] == '/'));
        if (*p == '*' && !leading_dot) {
            star = ++p;
            star_name = n;
            continue;
        }
        if (*p == '?' && !leading_dot && !((flags & FNM_PATHNAME) && *n == '/')) {
            p++, n++;
            continue;
        }
        if (*p == '[' && !leading_dot && !((flags & FNM_PATHNAME) && *n == '/')) {
            const char *after;
            bool fits = bracket(p + 1, *n, &after);
            if (after && fits) {
                p = after, n++;
                continue;
            }
            if (after == NULL && *n == '[') {  /* an unclosed '[' matches itself */
                p++, n++;
                continue;
            }
        } else if (*p == '\\' && !(flags & FNM_NOESCAPE) && p[1] && p[1] == *n) {
            p += 2, n++;
            continue;
        } else if (*p && *p != '*' && *p != '?' && *p != '[' && *p == *n) {
            p++, n++;
            continue;
        }
        /* No fit here: let the last '*' take one more character. */
        if (star && !((flags & FNM_PATHNAME) && *star_name == '/')) {
            p = star;
            n = ++star_name;
            continue;
        }
        return FNM_NOMATCH;
    }
    while (*p == '*') p++;
    return *p ? FNM_NOMATCH : 0;
}
