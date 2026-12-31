/* deluser [-r] NAME: take a person's account away, as root. -r deletes their home
   directory too. Without it that becomes /home/NAME.old, which only root can open:
   whoever gets the name or the number next does not get the files with it. */
#include "libc.h"
#include "account.h"
#include "files.h"

/* Does a program of theirs run? */
static bool is_busy(uid_t id) {
    char line[256];
    bool busy = false;
    FILE *f = fopen("/proc/tasks", "re");
    if (f == NULL) return false;
    while (fgets(line, sizeof(line), f)) {
        unsigned owner;
        if (sscanf(line, "%*d %*d %*d %u", &owner) == 1 && owner == id) busy = true;
    }
    fclose(f);
    return busy;
}

/* 0, or an error number. */
static int put_away(const char *home, const char *name, bool delete) {
    char old[64], kept[PATH_MAX];
    if (delete) return files_delete(home, NULL);
    snprintf(old, sizeof(old), "%s.old", name);
    if (!files_free_name(kept, "/home", old)) return errno;
    if (rename(home, kept) != 0 || chown(kept, 0, 0) != 0 || chmod(kept, 0700) != 0) return errno;
    printf("deluser: the files of %s are in %s\n", name, kept);
    return 0;
}

int main(int argc, char **argv) {
    bool delete = false;
    int c;
    while ((c = getopt(argc, argv, "r")) != -1) {
        if (c == 'r') delete = true;
        else argc = 0;
    }
    if (argc - optind != 1) {
        fprintf(stderr, "usage: deluser [-r] NAME\n");
        return 2;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "deluser: only root can remove users\n");
        return 1;
    }
    char name[32], home[64];
    struct passwd *pw = account_valid_name(argv[optind]) ? getpwnam(argv[optind]) : NULL;
    if (pw == NULL) {
        fprintf(stderr, "deluser: no such user\n");
        return 1;
    }
    if (!account_is_person(pw->pw_uid)) {
        fprintf(stderr, "deluser: %s is a part of the system\n", pw->pw_name);
        return 1;
    }
    snprintf(name, sizeof(name), "%s", pw->pw_name);
    snprintf(home, sizeof(home), "/home/%s", name);
    if (is_busy(pw->pw_uid)) {
        fprintf(stderr, "deluser: %s is logged in, or a program of theirs still runs\n", name);
        return 1;
    }
    struct stat st;             /* only the home that adduser made, and only if it is theirs */
    bool has_home = strcmp(pw->pw_dir, home) == 0 && lstat(home, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == pw->pw_uid;
    if (account_remove(name) != 0) {
        fprintf(stderr, "deluser: %s\n", strerror(errno));
        return 1;
    }
    int error = has_home ? put_away(home, name, delete) : 0;
    if (error) {
        fprintf(stderr, "deluser: %s is removed, but not all of %s: %s\n", name, home, strerror(error));
        return 1;
    }
    printf("deluser: %s is removed\n", name);
    return 0;
}
