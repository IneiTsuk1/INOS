/* mv FROM TO, or mv FROM... DIRECTORY: rename. Across file systems a
   file is copied, then removed. */
#include "libc.h"

static bool is_directory(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int copy_then_remove(const char *from, const char *to) {
    FILE *in = fopen(from, "r");
    FILE *out = in ? fopen(to, "w") : NULL;
    if (in == NULL || out == NULL) {
        fprintf(stderr, "mv: %s: %s\n", in ? to : from, strerror(errno));
        if (in) fclose(in);
        return 1;
    }
    char buffer[8192];
    size_t n;
    while ((n = fread(buffer, 1, sizeof(buffer), in)) > 0) fwrite(buffer, 1, n, out);
    bool ok = !ferror(in) && !ferror(out);
    fclose(in);
    if (fclose(out) != 0) ok = false;
    if (!ok) {
        fprintf(stderr, "mv: copying %s failed\n", from);
        unlink(to);
        return 1;
    }
    return unlink(from) == 0 ? 0 : 1;
}

static int move(const char *from, const char *to) {
    if (rename(from, to) == 0) return 0;
    if (errno == EXDEV && !is_directory(from)) return copy_then_remove(from, to);
    fprintf(stderr, "mv: %s -> %s: %s\n", from, to, strerror(errno));
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: mv FROM TO, or mv FROM... DIRECTORY\n");
        return 2;
    }
    const char *target = argv[argc - 1];
    if (argc == 3 && !is_directory(target)) return move(argv[1], target);
    if (!is_directory(target)) {
        fprintf(stderr, "mv: %s is not a directory\n", target);
        return 1;
    }
    int result = 0;
    for (int i = 1; i < argc - 1; i++) {
        const char *slash = strrchr(argv[i], '/');
        char *to;
        if (asprintf(&to, "%s/%s", target, slash && slash[1] ? slash + 1 : argv[i]) < 0) return 1;
        result |= move(argv[i], to);
        free(to);
    }
    return result;
}
