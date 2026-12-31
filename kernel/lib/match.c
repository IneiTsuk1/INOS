#include <stddef.h>
#include "match.h"

bool wildcard_match(const char *pattern, const char *text) {
    /* Walk both strings. When a '*' is passed, remember where: if a later
       character does not fit, go back and let the '*' swallow one more
       character of the text. */
    const char *star = NULL, *star_text = NULL;
    while (*text) {
        if (*pattern == '*') {
            star = pattern++;
            star_text = text;
        } else if (*pattern == '?' || *pattern == *text) {
            pattern++;
            text++;
        } else if (star) {
            pattern = star + 1;
            text = ++star_text;
        } else {
            return false;
        }
    }
    while (*pattern == '*') pattern++;           /* trailing stars match nothing */
    return *pattern == '\0';
}

bool has_wildcards(const char *pattern) {
    for (; *pattern; pattern++) {
        if (*pattern == '*' || *pattern == '?') return true;
    }
    return false;
}
