/* caps: what programs may do that only root may (docs/security.md).
     caps                      this program: so, what the shell's programs may do
     caps list                 every program that runs
     caps run [-u USER] [-l CAPS] [-k CAPS] PROGRAM [ARGUMENTS]
                               start one with less: -l is the most it can ever
                               have, -k what it has without being root */
#include "libc.h"
#include "caps.h"

static int usage(void) {
    fprintf(stderr, "usage: caps [list | run [-u USER] [-l CAPS] [-k CAPS] PROGRAM [ARGUMENTS]]\n"
                    "CAPS: all, none, or some of files,read-files,users,processes,resources,mount,network,power,display,services,modules\n");
    return 2;
}

static int complain(const char *what, const char *why) {
    fprintf(stderr, "caps: %s: %s\n", what, why);
    return 1;
}

static int show_own(void) {
    char now[128], limit[128];
    caps_text(caps_now(), now, sizeof(now));
    caps_text(caps_limit(CAP_ALL), limit, sizeof(limit));
    printf("now: %s\nat most: %s\ngiven up: %d\n", now, limit, deny(0, 0));
    return 0;
}

static int list(void) {
    char line[128], name[32], has[128], limit[128];
    FILE *f = fopen("/proc/caps", "re");
    if (f == NULL) return complain("/proc/caps", strerror(errno));
    printf("%5s %-8s %-16s %-24s %s\n", "ID", "USER", "NAME", "MAY", "AT MOST");
    while (fgets(line, sizeof(line), f)) {
        int id;
        unsigned uid, now, most, denied;
        if (sscanf(line, "%d %u %x %x %x %31[^\n]", &id, &uid, &now, &most, &denied, name) != 6) continue;
        const struct passwd *pw = getpwuid(uid);
        char user[16];
        if (pw) snprintf(user, sizeof(user), "%s", pw->pw_name);
        else snprintf(user, sizeof(user), "%u", uid);
        caps_text((int)now, has, sizeof(has));
        caps_text((int)most, limit, sizeof(limit));
        printf("%5d %-8s %-16s %-24s %s%s\n", id, user, name, has, limit, denied ? ", an app's limits" : "");
    }
    fclose(f);
    return 0;
}

static int run(int argc, char **argv) {
    int limit = CAP_ALL, keep = 0, c;
    const char *user = NULL;
    while ((c = getopt(argc, argv, "+u:l:k:")) != -1) {
        if (c == 'u') user = optarg;
        else if (c == 'l' && caps_from_text(optarg, &limit)) continue;
        else if (c == 'k' && caps_from_text(optarg, &keep)) continue;
        else return usage();
    }
    if (optind >= argc) return usage();
    /* The limit is last: becoming the user may need what it takes away. */
    if (caps_keep(keep) < 0) return complain("-k", "you do not have that yourself");
    if (user) {
        const struct passwd *pw = getpwnam(user);
        if (pw == NULL) return complain(user, "there is no such user");
        uid_t uid = pw->pw_uid;
        if (setgid(pw->pw_gid) < 0 || setuid(uid) < 0) return complain(user, strerror(errno));
    }
    if (caps_limit(limit) < 0) return complain("-l", strerror(errno));
    execvp(argv[optind], argv + optind);
    return complain(argv[optind], strerror(errno));
}

int main(int argc, char **argv) {
    if (argc == 1) return show_own();
    if (argc == 2 && strcmp(argv[1], "list") == 0) return list();
    if (strcmp(argv[1], "run") == 0) return run(argc - 1, argv + 1);
    return usage();
}
