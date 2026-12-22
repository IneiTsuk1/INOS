/* rm [-r] [-f] PATH...: remove files (and with -r, directories with
   everything in them). -f: no error for a missing file. */
#include "libc.h"

static bool recursive, force;

static int remove_path(const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0) {
        if (force && errno == ENOENT) return 0;
        fprintf(stderr, "rm: %s: %s\n", path, strerror(errno));
        return 1;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (unlink(path) == 0) return 0;
        fprintf(stderr, "rm: %s: %s\n", path, strerror(errno));
        return 1;
    }
    if (!recursive) {
        fprintf(stderr, "rm: %s is a directory (use -r)\n", path);
        return 1;
    }
    DIR *d = opendir(path);
    if (d == NULL) {
        fprintf(stderr, "rm: %s: %s\n", path, strerror(errno));
        return 1;
    }
    /* Collect the names first: removing while reading would skip some. */
    char **names = NULL;
    size_t count = 0, room = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (count == room) {
            room = room ? room * 2 : 32;
            char **bigger = realloc(names, room * sizeof(char *));
            if (bigger == NULL) break;
            names = bigger;
        }
        if (asprintf(&names[count], "%s/%s", path, e->d_name) >= 0) count++;
    }
    closedir(d);
    int result = 0;
    for (size_t i = 0; i < count; i++) {
        result |= remove_path(names[i]);
        free(names[i]);
    }
    free(names);
    if (rmdir(path) < 0) {
        fprintf(stderr, "rm: %s: %s\n", path, strerror(errno));
        result = 1;
    }
    return result;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "rRf")) != -1) {
        if (c == 'r' || c == 'R') recursive = true;
        else if (c == 'f') force = true;
        else return 2;
    }
    if (optind == argc && !force) {
        fprintf(stderr, "Usage: rm [-r] [-f] PATH...\n");
        return 2;
    }
    int result = 0;
    for (int i = optind; i < argc; i++) result |= remove_path(argv[i]);
    return result;
}
