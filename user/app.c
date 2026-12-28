/* app: the apps on this machine (docs/apps.md): list them, start them, and
   install and remove them. A package is a tar archive of an app's folder, so
   `tar --format=ustar -cf NAME.app NAME` on another machine makes one too.

   Root installs for everyone, in /apps; anyone else for themselves, in .apps
   in their home directory. */
#include "libc.h"
#include "apps.h"
#include "files.h"

static const char usage[] =
    "Usage: app list                      what is installed\n"
    "       app info NAME|PACKAGE|FOLDER  what it is, and what it may do\n"
    "       app run NAME [ARGUMENTS]      start it, with its permissions only\n"
    "       app open FILE                 start the app for this file\n"
    "       app install PACKAGE|FOLDER    or update; as root for everyone\n"
    "       app remove NAME\n"
    "       app pack FOLDER PACKAGE       make a package\n";

static int complain(const char *what, const char *why) {
    fprintf(stderr, "app: %s: %s\n", what, why);
    return 1;
}

/* ---- Archives (ustar) ------------------------------------------------------------ */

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

/* Unpack `package` in the folder `into`, which is empty. It must hold one
   folder with everything in it: its name goes in `name`. */
static const char *unpack(const char *package, const char *into, char *name, size_t name_size) {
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
        if (asprintf(&a, "%s/%s", path, e->d_name) < 0) return false;
        if (asprintf(&b, "%s/%s", inner, e->d_name) < 0) return false;
        ok = pack_one(out, a, b);
        free(a);
        free(b);
    }
    closedir(d);
    return ok;
}

static int pack(const char *folder, const char *package) {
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

/* ---- What it is ------------------------------------------------------------------- */

static int list(void) {
    int count;
    struct app_info *all = apps_installed(&count);
    for (int i = 0; i < count; i++) {
        printf("%-16s %-10s %s%s\n", all[i].name, all[i].version, all[i].title, all[i].own ? " (only yours)" : "");
    }
    free(all);
    return 0;
}

static void show(const struct app_info *app) {
    printf("%s %s (%s)\n", app->title, app->version, app->id);
    if (app->about[0]) printf("%s\n", app->about);
    if (app->opens[0]) printf("Opens: %s\n", app->opens);
    printf("It may:\n");
    const char *name, *words;
    bool any = false;
    int allows;
    for (int i = 0; apps_permission(i, &name, &words, &allows); i++) {
        /* `files` says it all: `files-read` goes without saying. `all` alone, too. */
        bool has = (app->denied & allows) == 0, less = false;
        if (allows == DENY_READ && !(app->denied & DENY_WRITE)) less = true;
        if (allows != DENY_ALL && app->denied == 0) less = true;
        if (has && !less) printf("  %s\n", words);
        any |= has;
    }
    if (!any) printf("  Nothing special\n");
}

/* Bring a package or folder into `work`, an empty folder, and read it there. */
static const char *stage(const char *from, const char *work, struct app_info *app) {
    char name[APP_NAME_MAX], dir[PATH_MAX], real[PATH_MAX];
    struct stat st;
    const char *problem = NULL;
    if (stat(from, &st) < 0) return strerror(errno);
    if (S_ISDIR(st.st_mode)) {
        if (realpath(from, real) == NULL) return strerror(errno);
        if (snprintf(name, sizeof(name), "%s", strrchr(real, '/') + 1) >= (int)sizeof(name)) return "the folder's name is too long";
        snprintf(dir, sizeof(dir), "%s/%s", work, name);
        int error = files_copy(real, dir, NULL);
        if (error) return strerror(error);
    } else {
        problem = unpack(from, work, name, sizeof(name));
        if (problem) return problem;
        snprintf(dir, sizeof(dir), "%s/%s", work, name);
    }
    problem = apps_read(dir, app);
    if (problem) return problem;
    /* Nothing outside the folder may run, or it would not be what was installed. */
    if (strncmp(app->program, app->dir, strlen(app->dir)) != 0 ||
        (app->icon[0] && strncmp(app->icon, app->dir, strlen(app->dir)) != 0)) return "its program is not in its folder";
    return lstat(app->program, &st) < 0 || !S_ISREG(st.st_mode) ? "its program is not a file" : NULL;
}

static int info(const char *what) {
    struct app_info app;
    char work[] = "/tmp/app-XXXXXX";
    if (apps_find(what, &app)) {
        show(&app);
        return 0;
    }
    if (access(what, F_OK) < 0) return complain(what, "there is no such app or package");
    if (mkdtemp(work) == NULL) return complain(work, strerror(errno));
    const char *problem = stage(what, work, &app);
    files_delete(work, NULL);
    if (problem) return complain(what, problem);
    show(&app);
    return 0;
}

/* ---- Installing --------------------------------------------------------------------- */

static bool target_dir(char *out, size_t size) {
    const char *home = getenv("HOME");
    if (geteuid() == 0) return snprintf(out, size, APPS_DIR) < (int)size;
    if (home == NULL || home[0] != '/') {
        errno = ENOENT;
        return false;
    }
    return snprintf(out, size, "%s/" APPS_OWN_DIR, home) < (int)size;
}

/* Why this may not be installed; NULL if it may. `there`: an older one is. */
static const char *conflict(const struct app_info *app, const char *place, bool *there) {
    const char *problem = NULL;
    struct stat st;
    int count;
    *there = lstat(place, &st) == 0;
    struct app_info *all = apps_installed(&count);
    for (int i = 0; i < count && problem == NULL; i++) {
        bool same_name = strcmp(all[i].name, app->name) == 0, same_id = strcmp(all[i].id, app->id) == 0;
        if (same_name && !same_id) problem = "another app has its name";
        else if (same_id && !same_name) problem = "it is installed under another name";
        else if (same_name && strcmp(all[i].dir, place) != 0) problem = all[i].own ? "you have it for yourself: remove that first"
                                                                                   : "everyone has it already";
    }
    free(all);
    return problem;
}

static int install(const char *from) {
    char target[256], work[300], place[300], old[340];
    struct app_info app;
    bool there = false;
    if (!target_dir(target, sizeof(target))) return complain(from, strerror(errno));
    if (mkdir(target, 0755) < 0 && errno != EEXIST) return complain(target, strerror(errno));
    /* Beside where it goes, so that putting it there is one rename. The list
       of apps leaves out names that start with a dot. */
    snprintf(work, sizeof(work), "%s/.new-XXXXXX", target);
    if (mkdtemp(work) == NULL) return complain(target, strerror(errno));
    const char *problem = stage(from, work, &app);
    if (problem == NULL) {
        snprintf(place, sizeof(place), "%s/%s", target, app.name);
        snprintf(old, sizeof(old), "%s/.old", work);
        problem = conflict(&app, place, &there);
    }
    if (problem == NULL && there && rename(place, old) < 0) problem = strerror(errno);
    if (problem == NULL && rename(app.dir, place) < 0) {
        problem = strerror(errno);
        if (there) rename(old, place);
    }
    files_delete(work, NULL);                   /* with the old one in it */
    if (problem) return complain(from, problem);
    printf("%s %s %s\n", there ? "Updated" : "Installed", app.title, app.version);
    return 0;
}

static int uninstall(const char *name) {
    struct app_info app;
    char gone[160];
    if (!apps_find(name, &app)) return complain(name, "there is no such app");
    if (!app.own && geteuid() != 0) return complain(name, "it is everyone's: only root can remove it");
    snprintf(gone, sizeof(gone), "%.*s.old-%s", (int)(strrchr(app.dir, '/') + 1 - app.dir), app.dir, app.name);
    files_delete(gone, NULL);                   /* from a time that did not end well */
    if (rename(app.dir, gone) < 0) return complain(name, strerror(errno));
    int error = files_delete(gone, NULL);
    if (error) return complain(gone, strerror(error));
    printf("Removed %s\n", app.title);
    return 0;
}

/* ---- Starting -------------------------------------------------------------------------- */

/* Become the app. It gets exactly the permissions in its manifest: the rest
   is given up when the program changes. */
static int run(const struct app_info *app, char **arguments) {
    int count = 0;
    while (arguments[count]) count++;
    char **argv = calloc((size_t)count + 2, sizeof(*argv));
    if (argv == NULL) return complain(app->name, strerror(errno));
    argv[0] = (char *)app->program;
    for (int i = 0; i < count; i++) argv[i + 1] = arguments[i];
    const char *failed = app->name;
    /* It returns what is given up already: something, if an app started us. */
    if (deny(app->denied, DENY_AT_EXEC) >= 0) {
        execv(app->program, argv);
        failed = app->program;
    }
    int result = complain(failed, strerror(errno));
    free(argv);
    return result;
}

static int open_file(const char *file) {
    struct app_info app;
    char path[PATH_MAX];
    if (realpath(file, path) == NULL) return complain(file, strerror(errno));
    if (!apps_for_file(path, &app)) return complain(file, "no app opens this");
    return run(&app, (char *[]){ path, NULL });
}

int main(int argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "";
    struct app_info app;
    umask(022);
    if (argc == 2 && strcmp(what, "list") == 0) return list();
    if (argc == 3 && strcmp(what, "info") == 0) return info(argv[2]);
    if (argc >= 3 && strcmp(what, "run") == 0) {
        return apps_find(argv[2], &app) ? run(&app, argv + 3) : complain(argv[2], "there is no such app");
    }
    if (argc == 3 && strcmp(what, "open") == 0) return open_file(argv[2]);
    if (argc == 3 && strcmp(what, "install") == 0) return install(argv[2]);
    if (argc == 3 && strcmp(what, "remove") == 0) return uninstall(argv[2]);
    if (argc == 4 && strcmp(what, "pack") == 0) return pack(argv[2], argv[3]);
    fputs(usage, stderr);
    return 2;
}
