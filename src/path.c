#include "path.h"
#include "string.h"

bool path_resolve(const char *cwd, const char *input, char *out) {
    /* First glue together the whole path, unresolved. */
    char joined[PATH_MAX * 2];
    size_t length = 0;
    const char *start;
    if (input[0] == '~' && (input[1] == '\0' || input[1] == '/')) {
        start = HOME_DIR;                         /* "~/x" is "/home/x" */
        input++;
    } else if (input[0] == '/') {
        start = "";
    } else {
        start = cwd;
    }
    size_t start_length = strlen(start), input_length = strlen(input);
    if (start_length + input_length + 2 > sizeof(joined)) return false;
    memcpy(joined, start, start_length);
    length = start_length;
    joined[length++] = '/';
    memcpy(joined + length, input, input_length + 1);

    /* Then copy it name by name, dropping "." and taking a name off for "..". */
    size_t used = 0;
    const char *p = joined;
    while (*p) {
        while (*p == '/') p++;
        if (*p == '\0') break;
        size_t n = 0;
        while (p[n] && p[n] != '/') n++;
        if (n == 1 && p[0] == '.') {
            /* "." is where we are already */
        } else if (n == 2 && p[0] == '.' && p[1] == '.') {
            while (used > 0 && out[used - 1] != '/') used--;   /* back over the name */
            if (used > 0) used--;                                /* and its '/' */
        } else {
            if (used + 1 + n + 1 > PATH_MAX) return false;
            out[used++] = '/';
            memcpy(out + used, p, n);
            used += n;
        }
        p += n;
    }
    if (used == 0) out[used++] = '/';            /* everything cancelled out: the root */
    out[used] = '\0';
    return true;
}
