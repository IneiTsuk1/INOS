/* basename PATH [SUFFIX]: the last part of a path, without SUFFIX. */
#include "libc.h"

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "Usage: basename PATH [SUFFIX]\n");
        return 2;
    }
    char *p = argv[1];
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') p[--n] = '\0';
    char *slash = strrchr(p, '/');
    char *base = slash && slash[1] ? slash + 1 : p;
    size_t length = strlen(base);
    if (argc == 3) {
        size_t s = strlen(argv[2]);
        if (s < length && strcmp(base + length - s, argv[2]) == 0) base[length - s] = '\0';
    }
    puts(base);
    return 0;
}
