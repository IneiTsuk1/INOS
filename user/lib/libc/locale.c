/* Locales: only "C". setlocale accepts "C", "POSIX" and "" (the
   environment's, which is "C" here too) and refuses the rest. */
#include "libc.h"

char *setlocale(int category, const char *locale) {
    if (category < LC_ALL || category > LC_MESSAGES) return NULL;
    if (locale == NULL || locale[0] == '\0' || strcmp(locale, "C") == 0 || strcmp(locale, "POSIX") == 0) {
        return (char *)"C";
    }
    return NULL;
}

struct lconv *localeconv(void) {
    static struct lconv c = {
        ".", "", "", "", "", "", "", "", "", "",
        127, 127, 127, 127, 127, 127, 127, 127,
    };
    return &c;
}

void __assert_failed(const char *expression, const char *file, int line, const char *function) {
    fprintf(stderr, "%s:%d: %s: assertion failed: %s\n", file, line, function, expression);
    abort();
}
