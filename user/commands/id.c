/* id [USER]: show user and group ids, with their names. */
#include "libc.h"

static void show(const char *label, unsigned id, bool user) {
    printf("%s=%u", label, id);
    if (user) {
        struct passwd *pw = getpwuid(id);
        if (pw) printf("(%s)", pw->pw_name);
    } else {
        struct group *gr = getgrgid(id);
        if (gr) printf("(%s)", gr->gr_name);
    }
}

int main(int argc, char **argv) {
    bool only_user = false, only_group = false, names = false;
    int c;
    while ((c = getopt(argc, argv, "ugn")) != -1) {
        if (c == 'u') only_user = true;
        else if (c == 'g') only_group = true;
        else if (c == 'n') names = true;
        else {
            fprintf(stderr, "usage: id [-u|-g [-n]] [USER]\n");
            return 2;
        }
    }
    uid_t uid = getuid(), euid = geteuid();
    gid_t gid = getgid(), egid = getegid();
    if (optind < argc) {
        struct passwd *pw = getpwnam(argv[optind]);
        if (pw == NULL) {
            fprintf(stderr, "id: %s: no such user\n", argv[optind]);
            return 1;
        }
        uid = euid = pw->pw_uid;
        gid = egid = pw->pw_gid;
    }
    if (only_user || only_group) {
        unsigned id = only_user ? euid : egid;
        if (names) {
            const char *name = NULL;
            if (only_user) { struct passwd *pw = getpwuid(id); if (pw) name = pw->pw_name; }
            else { struct group *gr = getgrgid(id); if (gr) name = gr->gr_name; }
            if (name) printf("%s\n", name);
            else printf("%u\n", id);
        } else {
            printf("%u\n", id);
        }
        return 0;
    }
    show("uid", uid, true);
    printf(" ");
    show("gid", gid, false);
    if (euid != uid) { printf(" "); show("euid", euid, true); }
    if (egid != gid) { printf(" "); show("egid", egid, false); }
    printf("\n");
    return 0;
}
