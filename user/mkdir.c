/* mkdir [-p] DIRECTORY...: make directories. -p makes the ones above it
   too, and is quiet if it is there already. */
#include "libc.h"

static int make(char *path, bool parents) {
    if (parents) {
        for (char *p = path + 1; *p; p++) {
            if (*p != '/') continue;
            *p = '\0';
            if (mkdir(path, 0755) < 0 && errno != EEXIST) {
                fprintf(stderr, "mkdir: %s: %s\n", path, strerror(errno));
                return 1;
            }
            *p = '/';
        }
    }
    if (mkdir(path, 0755) == 0) return 0;
    if (parents && errno == EEXIST) return 0;
    fprintf(stderr, "mkdir: %s: %s\n", path, strerror(errno));
    return 1;
}

int main(int argc, char **argv) {
    bool parents = false;
    int c;
    while ((c = getopt(argc, argv, "p")) != -1) {
        if (c == 'p') parents = true;
        else return 2;
    }
    if (optind == argc) {
        fprintf(stderr, "Usage: mkdir [-p] DIRECTORY...\n");
        return 2;
    }
    int result = 0;
    for (int i = optind; i < argc; i++) result |= make(argv[i], parents);
    return result;
}
