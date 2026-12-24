/* The trash: .trash in the user's home directory. What was deleted is in
   .trash/files, and .trash/info has a file with the same name for each, with
   the path it had. */
#include "filemanager.h"

static char files_dir[PATH_MAX], info_dir[PATH_MAX];

const char *trash_dir(void) {
    const char *home = getenv("HOME");
    char top[PATH_MAX];
    if (files_dir[0] == '\0' && home && home[0] == '/') {
        if (!files_join(top, home, ".trash") || !files_join(files_dir, top, "files") ||
            !files_join(info_dir, top, "info")) return "";
        mkdir(top, 0700);
        mkdir(info_dir, 0700);
        mkdir(files_dir, 0700);
        if (access(files_dir, W_OK) < 0 || access(info_dir, W_OK) < 0) files_dir[0] = '\0';
    }
    return files_dir;
}

bool in_trash(const char *dir) {
    const char *trash = trash_dir();
    size_t n = strlen(trash);
    return n > 0 && strncmp(dir, trash, n) == 0 && (dir[n] == '\0' || dir[n] == '/');
}

static bool put_one(const char *path) {
    char place[PATH_MAX], info[PATH_MAX];
    if (!free_name(place, files_dir, strrchr(path, '/') + 1) ||
        !files_join(info, info_dir, strrchr(place, '/') + 1)) return false;
    FILE *f = fopen(info, "we");
    if (f == NULL) return false;
    fputs(path, f);
    if (fclose(f) == 0 && rename(path, place) == 0) return true;
    unlink(info);
    return false;
}

bool trash_put(char *const *paths, int count, bool *stayed, int *left) {
    *left = 0;
    for (int i = 0; i < count; i++) {
        stayed[i] = trash_dir()[0] == '\0' || in_trash(paths[i]) || !put_one(paths[i]);
        *left += stayed[i];
    }
    return *left == 0;
}

int trash_restore(const char *path) {
    char info[PATH_MAX], was[PATH_MAX];
    struct stat st;
    if (!files_join(info, info_dir, strrchr(path, '/') + 1)) return errno;
    FILE *f = fopen(info, "re");
    if (f == NULL) return errno;
    size_t n = fread(was, 1, sizeof(was) - 1, f);
    fclose(f);
    was[n] = '\0';
    if (was[0] != '/') return EINVAL;
    if (lstat(was, &st) == 0) return EEXIST;
    if (rename(path, was) < 0) return errno;
    unlink(info);
    return 0;
}

void trash_forget(const char *path) {
    char info[PATH_MAX];
    if (files_join(info, info_dir, strrchr(path, '/') + 1)) unlink(info);
}
