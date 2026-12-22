/* cp [-r] FROM TO, or cp [-r] FROM... DIRECTORY: copy files (and with
   -r, directories and everything in them). */
#include "libc.h"

static bool recursive;

static bool is_directory(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash && slash[1] ? slash + 1 : path;
}

static int copy_file(const char *from, const char *to) {
    int in = open(from, O_RDONLY);
    if (in < 0) {
        fprintf(stderr, "cp: %s: %s\n", from, strerror(errno));
        return 1;
    }
    struct stat st;
    fstat(in, &st);
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
    if (out < 0) {
        fprintf(stderr, "cp: %s: %s\n", to, strerror(errno));
        close(in);
        return 1;
    }
    static char buffer[65536];
    ssize_t n;
    int result = 0;
    while ((n = read(in, buffer, sizeof(buffer))) > 0) {
        for (ssize_t done = 0; done < n;) {
            ssize_t w = write(out, buffer + done, (size_t)(n - done));
            if (w <= 0) {
                fprintf(stderr, "cp: %s: %s\n", to, strerror(errno));
                result = 1;
                n = -1;
                break;
            }
            done += w;
        }
        if (result) break;
    }
    if (n < 0 && !result) {
        fprintf(stderr, "cp: %s: %s\n", from, strerror(errno));
        result = 1;
    }
    close(in);
    if (close(out) < 0) result = 1;
    return result;
}

static int copy(const char *from, const char *to) {
    if (!is_directory(from)) return copy_file(from, to);
    if (!recursive) {
        fprintf(stderr, "cp: %s is a directory (use -r)\n", from);
        return 1;
    }
    if (mkdir(to, 0755) < 0 && errno != EEXIST) {
        fprintf(stderr, "cp: %s: %s\n", to, strerror(errno));
        return 1;
    }
    DIR *d = opendir(from);
    if (d == NULL) {
        fprintf(stderr, "cp: %s: %s\n", from, strerror(errno));
        return 1;
    }
    int result = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char *a, *b;
        if (asprintf(&a, "%s/%s", from, e->d_name) < 0) return 1;
        if (asprintf(&b, "%s/%s", to, e->d_name) < 0) return 1;
        result |= copy(a, b);
        free(a);
        free(b);
    }
    closedir(d);
    return result;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "rR")) != -1) {
        if (c == 'r' || c == 'R') recursive = true;
        else return 2;
    }
    int count = argc - optind;
    if (count < 2) {
        fprintf(stderr, "Usage: cp [-r] FROM TO, or cp [-r] FROM... DIRECTORY\n");
        return 2;
    }
    const char *target = argv[argc - 1];
    if (count == 2 && !is_directory(target)) return copy(argv[optind], target);
    if (!is_directory(target)) {
        fprintf(stderr, "cp: %s is not a directory\n", target);
        return 1;
    }
    int result = 0;
    for (int i = optind; i < argc - 1; i++) {
        char *to;
        if (asprintf(&to, "%s/%s", target, base_name(argv[i])) < 0) return 1;
        result |= copy(argv[i], to);
        free(to);
    }
    return result;
}
