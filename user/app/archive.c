/* Packages: tar archives (ustar) of one folder. A signature behind the archive
   (appsign.h) is not looked at here. */
#include "app.h"
#include "files.h"

#define BLOCK      512
#define MOST_FILES 4096
#define MOST_BYTES (256u << 20)

struct tar_header {
    char name[100], mode[8], uid[8], gid[8], size[12], mtime[12], checksum[8], type, link[100];
    char magic[6], version[2], user[32], group[32], major[8], minor[8], prefix[155], padding[12];
};
_Static_assert(sizeof(struct tar_header) == BLOCK, "a tar header is one block");

static unsigned header_sum(const struct tar_header *h) {
    unsigned sum = 8 * ' ';                     /* the sum itself counts as spaces */
    const unsigned char *bytes = (const unsigned char *)h;
    for (size_t i = 0; i < BLOCK; i++) {
        if (i < offsetof(struct tar_header, checksum) || i >= offsetof(struct tar_header, type)) sum += bytes[i];
    }
    return sum;
}

static bool octal(const char *field, size_t size, uint64_t *out) {
    size_t i = 0;
    *out = 0;
    while (i < size && field[i] == ' ') i++;
    for (; i < size && field[i] >= '0' && field[i] <= '7'; i++) *out = *out * 8 + (uint64_t)(field[i] - '0');
    return i == size || field[i] == '\0' || field[i] == ' ';
}

/* May an archive make this file? Only inside the one folder that it holds. */
static bool safe_path(const char *path) {
    if (*path == '\0' || *path == '/') return false;
    for (const char *p = path; *p; p += *p == '/') {
        size_t n = strcspn(p, "/");
        if (n == 0 || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.')) return false;
        p += n;
    }
    return true;
}

/* Make the folders on the way to `path`, below `from`. */
static bool make_parents(char *path, char *from) {
    for (char *slash = strchr(from, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash = '\0';
        int result = mkdir(path, 0755);
        *slash = '/';
        if (result < 0 && errno != EEXIST) return false;
    }
    return true;
}

/* Take one file's bytes out of the archive. */
static const char *unpack_file(FILE *f, const char *path, uint64_t size, bool program) {
    char block[BLOCK];
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, program ? 0755 : 0644);
    FILE *out = fd < 0 ? NULL : fdopen(fd, "w");
    const char *problem = out ? NULL : strerror(errno);
    while (size > 0 && problem == NULL) {
        size_t n = size < BLOCK ? (size_t)size : BLOCK;
        if (fread(block, 1, BLOCK, f) != BLOCK) problem = "the package is cut short";
        else if (fwrite(block, 1, n, out) != n) problem = strerror(errno);
        size -= n;
    }
    if (out && fclose(out) != 0 && problem == NULL) problem = strerror(errno);
    else if (out == NULL && fd >= 0) close(fd);
    return problem;
}

const char *unpack(const char *package, const char *into, char *name, size_t name_size) {
    struct tar_header h;
    const char *problem = NULL;
    uint64_t total = 0, size, mode;
    char inner[300], path[PATH_MAX];
    int files = 0;
    FILE *f = fopen(package, "re");
    if (f == NULL) return strerror(errno);
    name[0] = '\0';
    while (problem == NULL && fread(&h, 1, BLOCK, f) == BLOCK && h.name[0] != '\0') {
        uint64_t sum;
        if (memcmp(h.magic, "ustar", 5) != 0 || !octal(h.checksum, sizeof(h.checksum), &sum) || sum != header_sum(&h) ||
            !octal(h.size, sizeof(h.size), &size) || !octal(h.mode, sizeof(h.mode), &mode)) {
            problem = "this is not a package";
            break;
        }
        snprintf(inner, sizeof(inner), "%.155s%s%.100s", h.prefix, h.prefix[0] ? "/" : "", h.name);
        size_t n = strlen(inner), first = strcspn(inner, "/");
        while (n > 0 && inner[n - 1] == '/') inner[--n] = '\0';
        total += size;
        if (++files > MOST_FILES || size > MOST_BYTES || total > MOST_BYTES) problem = "the package is too big";
        else if (!safe_path(inner) || first >= name_size) problem = "the package has a file in a wrong place";
        else if (name[0] && (strlen(name) != first || strncmp(name, inner, first) != 0)) problem = "the package has more than one folder";
        else if (h.type != '0' && h.type != '\0' && h.type != '5') problem = "the package has something that is neither a file nor a folder";
        if (problem) break;
        snprintf(name, name_size, "%.*s", (int)first, inner);
        if (snprintf(path, sizeof(path), "%s/%s", into, inner) >= (int)sizeof(path)) problem = strerror(ENAMETOOLONG);
        else if (!make_parents(path, path + strlen(into) + 1)) problem = strerror(errno);
        else if (h.type == '5') problem = mkdir(path, 0755) < 0 && errno != EEXIST ? strerror(errno) : NULL;
        else if (inner[first] == '\0') problem = "the package has a file in a wrong place";
        else problem = unpack_file(f, path, size, mode & 0111);
    }
    fclose(f);
    return problem ? problem : name[0] ? NULL : "this is not a package";
}

static bool put_header(FILE *out, const char *inner, const struct stat *st) {
    struct tar_header h;
    bool folder = S_ISDIR(st->st_mode);
    memset(&h, 0, sizeof(h));
    if (snprintf(h.name, sizeof(h.name), "%s%s", inner, folder ? "/" : "") >= (int)sizeof(h.name)) {
        errno = ENAMETOOLONG;
        return false;
    }
    snprintf(h.mode, sizeof(h.mode), "%07o", (unsigned)(st->st_mode & 0111 ? 0755 : 0644));
    snprintf(h.uid, sizeof(h.uid), "%07o", 0u);
    snprintf(h.gid, sizeof(h.gid), "%07o", 0u);
    snprintf(h.size, sizeof(h.size), "%011lo", folder ? 0ul : (unsigned long)st->st_size);
    snprintf(h.mtime, sizeof(h.mtime), "%011lo", (unsigned long)st->st_mtime);
    h.type = folder ? '5' : '0';
    memcpy(h.magic, "ustar", 6);
    memcpy(h.version, "00", 2);
    snprintf(h.checksum, sizeof(h.checksum), "%06o", header_sum(&h));
    h.checksum[7] = ' ';
    return fwrite(&h, 1, BLOCK, out) == BLOCK;
}

/* Put `path` in the archive as `inner`, and what is in it. */
static bool pack_one(FILE *out, const char *path, const char *inner) {
    struct stat st;
    char block[BLOCK];
    if (lstat(path, &st) < 0) return false;
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
        errno = EINVAL;
        return false;
    }
    if (!put_header(out, inner, &st)) return false;
    if (S_ISREG(st.st_mode)) {
        FILE *f = fopen(path, "re");
        if (f == NULL) return false;
        bool ok = true;
        for (uint64_t left = (uint64_t)st.st_size; left > 0 && ok; ) {
            size_t n = left < BLOCK ? (size_t)left : BLOCK;
            memset(block, 0, sizeof(block));
            ok = fread(block, 1, n, f) == n && fwrite(block, 1, BLOCK, out) == BLOCK;
            left -= n;
        }
        fclose(f);
        return ok;
    }
    DIR *d = opendir(path);
    if (d == NULL) return false;
    bool ok = true;
    for (struct dirent *e; ok && (e = readdir(d)) != NULL; ) {
        char *a, *b;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (strcmp(e->d_name, APPS_SIGNER) == 0) continue;      /* who signed ours: not part of it */
        if (asprintf(&a, "%s/%s", path, e->d_name) < 0) return false;
        if (asprintf(&b, "%s/%s", inner, e->d_name) < 0) return false;
        ok = pack_one(out, a, b);
        free(a);
        free(b);
    }
    closedir(d);
    return ok;
}

int pack(const char *folder, const char *package) {
    char dir[PATH_MAX], end[2 * BLOCK] = { 0 };
    struct app_info app;
    if (realpath(folder, dir) == NULL) return complain(folder, strerror(errno));
    const char *problem = apps_read(dir, &app);
    if (problem) return complain(folder, problem);
    if (strncmp(app.program, app.dir, strlen(app.dir)) != 0) return complain(folder, "its program is part of the system");
    FILE *out = fopen(package, "we");
    if (out == NULL) return complain(package, strerror(errno));
    bool ok = pack_one(out, dir, app.name) && fwrite(end, 1, sizeof(end), out) == sizeof(end);
    int error = errno;
    if (fclose(out) != 0 && ok) {
        ok = false;
        error = errno;
    }
    if (ok) return 0;
    unlink(package);
    return complain(package, strerror(error));
}
