#include "files.h"
#include "libc.h"

#define BUFFER    65536
#define MOST_DEEP 32                    /* folders in folders: a stack has an end */

bool files_join(char *out, const char *dir, const char *name) {
    int n = snprintf(out, PATH_MAX, "%s%s%s", dir, strcmp(dir, "/") == 0 ? "" : "/", name);
    if (n > 0 && n < PATH_MAX) return true;
    errno = ENAMETOOLONG;
    return false;
}

bool files_free_name(char *out, const char *dir, const char *name) {
    struct stat st;
    char other[300];
    if (!files_join(out, dir, name)) return false;
    const char *dot = strrchr(name, '.');
    size_t base = dot && dot > name ? (size_t)(dot - name) : strlen(name);
    for (int n = 2; lstat(out, &st) == 0; n++) {
        snprintf(other, sizeof(other), "%.*s (%d)%s", (int)base, name, n, name + base);
        if (n > 9999 || !files_join(out, dir, other)) return false;
    }
    return true;
}

/* The error is about this path: the first one stays. */
static int failed(struct files_job *job, const char *path, int error) {
    if (job && job->problem[0] == '\0') snprintf(job->problem, sizeof(job->problem), "%s", path);
    return error ? error : EIO;
}

static bool stopped(const struct files_job *job) {
    return job && job->stop;
}

static bool is_dots(const char *name) {
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

static int copy_file(const char *from, const char *to, mode_t mode, struct files_job *job) {
    int error = 0, in = open(from, O_RDONLY | O_CLOEXEC);
    if (in < 0) return failed(job, from, errno);
    int out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode & 0777);
    if (out < 0) {
        error = failed(job, to, errno);
        close(in);
        return error;
    }
    char *buffer = malloc(BUFFER);
    if (buffer == NULL) error = failed(job, from, ENOMEM);
    while (error == 0) {
        ssize_t n = read(in, buffer, BUFFER);
        if (n < 0) error = failed(job, from, errno);
        if (n <= 0) break;
        for (ssize_t done = 0; done < n && error == 0; ) {
            ssize_t w = write(out, buffer + done, (size_t)(n - done));
            if (w <= 0) error = failed(job, to, w < 0 ? errno : ENOSPC);
            else done += w;
        }
        if (job) job->bytes += (uint64_t)n;
        if (error == 0 && stopped(job)) error = EINTR;
    }
    free(buffer);
    close(in);
    if (close(out) < 0 && error == 0) error = failed(job, to, errno);
    if (error) unlink(to);                      /* half a file is worse than none */
    else if (job) job->files++;
    return error;
}

static int copy_link(const char *from, const char *to, struct files_job *job) {
    char target[PATH_MAX];
    ssize_t n = readlink(from, target, sizeof(target) - 1);
    if (n < 0) return failed(job, from, errno);
    target[n] = '\0';
    if (symlink(target, to) < 0) return failed(job, to, errno);
    if (job) job->files++;
    return 0;
}

static int copy(const char *from, const char *to, struct files_job *job, int depth) {
    struct stat st;
    if (stopped(job)) return EINTR;
    if (lstat(from, &st) < 0) return failed(job, from, errno);
    if (S_ISLNK(st.st_mode)) return copy_link(from, to, job);
    if (S_ISREG(st.st_mode)) return copy_file(from, to, st.st_mode, job);
    if (!S_ISDIR(st.st_mode)) return failed(job, from, EINVAL);
    if (depth == MOST_DEEP) return failed(job, from, ENAMETOOLONG);
    /* Ours to write in until it is full. */
    if (mkdir(to, 0700) < 0) return failed(job, to, errno);
    DIR *d = opendir(from);
    if (d == NULL) return failed(job, from, errno);
    char *paths = malloc(2 * PATH_MAX), *a = paths, *b = paths ? paths + PATH_MAX : NULL;
    int error = paths ? 0 : failed(job, from, ENOMEM);
    for (struct dirent *e; error == 0 && (e = readdir(d)) != NULL; ) {
        if (is_dots(e->d_name)) continue;
        if (!files_join(a, from, e->d_name) || !files_join(b, to, e->d_name)) error = failed(job, from, ENAMETOOLONG);
        else error = copy(a, b, job, depth + 1);
    }
    free(paths);
    closedir(d);
    if (chmod(to, st.st_mode & 0777) < 0 && error == 0 && errno != EPERM) error = failed(job, to, errno);
    return error;
}

/* Would the copy be inside what is copied? Then it would never end. */
static bool inside(const char *from, const char *to) {
    char whole[PATH_MAX], parent[PATH_MAX], real[PATH_MAX];
    struct stat st;
    if (lstat(from, &st) < 0 || !S_ISDIR(st.st_mode) || realpath(from, whole) == NULL) return false;
    snprintf(parent, sizeof(parent), "%s", to);
    char *slash = strrchr(parent, '/');
    if (slash == NULL) strcpy(parent, ".");
    else if (slash == parent) parent[1] = '\0';
    else *slash = '\0';
    if (realpath(parent, real) == NULL) return false;
    size_t n = strlen(whole);
    return n == 1 || (strncmp(real, whole, n) == 0 && (real[n] == '/' || real[n] == '\0'));
}

int files_copy(const char *from, const char *to, struct files_job *job) {
    if (inside(from, to)) return failed(job, from, EINVAL);
    return copy(from, to, job, 0);
}

/* Another file system begins here. What is on a disk must not go because
   the place where it shows was deleted. */
static bool is_mount(const char *path) {
    char line[PATH_MAX], real[PATH_MAX], *save;
    bool found = false;
    FILE *f = realpath(path, real) ? fopen("/proc/mounts", "re") : NULL;
    while (f && !found && fgets(line, sizeof(line), f)) {
        char *where = strtok_r(line, " \n", &save);     /* "  /mnt  (ext2 on sda1)" */
        found = where && strcmp(where, real) == 0;
    }
    if (f) fclose(f);
    return found;
}

static int delete(const char *path, struct files_job *job, int depth) {
    struct stat st;
    if (stopped(job)) return EINTR;
    if (lstat(path, &st) < 0) return failed(job, path, errno);
    if (!S_ISDIR(st.st_mode)) {
        if (unlink(path) < 0) return failed(job, path, errno);
        if (job) job->files++;
        return 0;
    }
    if (depth == MOST_DEEP) return failed(job, path, ENAMETOOLONG);
    if (is_mount(path)) return failed(job, path, EBUSY);
    /* The names first: a directory that changes while it is read may skip some. */
    char (*names)[256] = malloc(32 * sizeof(*names) + PATH_MAX), *inner = names ? names[32] : NULL;
    int error = names ? 0 : failed(job, path, ENOMEM);
    while (error == 0) {
        int count = 0;
        DIR *d = opendir(path);
        if (d == NULL) {
            error = failed(job, path, errno);
            break;
        }
        for (struct dirent *e; count < 32 && (e = readdir(d)) != NULL; ) {
            if (!is_dots(e->d_name)) snprintf(names[count++], sizeof(names[0]), "%s", e->d_name);
        }
        closedir(d);
        if (count == 0) break;
        for (int i = 0; i < count && error == 0; i++) {
            error = files_join(inner, path, names[i]) ? delete(inner, job, depth + 1) : failed(job, path, ENAMETOOLONG);
        }
    }
    free(names);
    if (error) return error;
    return rmdir(path) < 0 ? failed(job, path, errno) : 0;
}

int files_delete(const char *path, struct files_job *job) {
    return delete(path, job, 0);
}

int files_move(const char *from, const char *to, struct files_job *job) {
    struct stat st;
    if (lstat(from, &st) < 0) return failed(job, from, errno);
    if (S_ISDIR(st.st_mode) && is_mount(from)) return failed(job, from, EBUSY);
    if (lstat(to, &st) == 0) return failed(job, to, EEXIST);
    if (inside(from, to)) return failed(job, from, EINVAL);
    if (rename(from, to) == 0) {
        if (job) job->files++;
        return 0;
    }
    if (errno != EXDEV) return failed(job, from, errno);
    int error = files_copy(from, to, job);
    if (error) {
        files_delete(to, NULL);                 /* `from` is still whole */
        return error;
    }
    return files_delete(from, job);
}

void files_measure(const char *path, uint64_t *bytes, int *files, const volatile bool *stop) {
    struct stat st;
    if ((stop && *stop) || lstat(path, &st) < 0) return;
    if (S_ISREG(st.st_mode)) {
        *bytes += (uint64_t)st.st_size;
        ++*files;
    }
    DIR *d = S_ISDIR(st.st_mode) && strlen(path) < PATH_MAX - 64 ? opendir(path) : NULL;
    if (d == NULL) return;
    char *inner = malloc(PATH_MAX);
    for (struct dirent *e; inner && (e = readdir(d)) != NULL; ) {
        if (!is_dots(e->d_name) && files_join(inner, path, e->d_name)) files_measure(inner, bytes, files, stop);
    }
    free(inner);
    closedir(d);
}

uint32_t files_look(const char *path) {
    uint32_t sum = 1;
    DIR *d = opendir(path);
    if (d == NULL) return 0;
    for (struct dirent *e; (e = readdir(d)) != NULL; ) {
        uint32_t one = 2166136261u ^ (uint32_t)e->d_ino;
        for (const char *p = e->d_name; *p; p++) one = (one ^ (unsigned char)*p) * 16777619u;
        sum += one;                             /* in any order */
    }
    closedir(d);
    return sum ? sum : 1;
}
