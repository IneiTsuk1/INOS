/* dirname PATH: everything before the last part of a path. */
#include "libc.h"

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: dirname PATH\n");
        return 2;
    }
    char *p = argv[1];
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') p[--n] = '\0';
    char *slash = strrchr(p, '/');
    if (slash == NULL) {
        puts(".");
    } else if (slash == p) {
        puts("/");
    } else {
        while (slash > p && slash[-1] == '/') slash--;
        *slash = '\0';
        puts(p);
    }
    return 0;
}
