/* passwd [USER]: change a password (item 71). Set-user-id root, so it
   can rewrite /etc/shadow; a user may only change their own, and must
   give the old one first. Root may set anyone's, and `passwd -l USER`
   locks an account. */
#include "libc.h"
#include "account.h"
#include "caps.h"

int main(int argc, char **argv) {
    bool lock = false;
    int c;
    while ((c = getopt(argc, argv, "l")) != -1) {
        if (c == 'l') lock = true;
        else {
            fprintf(stderr, "usage: passwd [-l] [USER]\n");
            return 2;
        }
    }
    if (geteuid() != 0) {
        fprintf(stderr, "passwd: not set-user-id root (chmod 4755 /bin/passwd as root)\n");
        return 1;
    }
    caps_limit(CAP_FILES);                      /* for /etc/shadow; nothing else of root's */
    uid_t me = getuid();
    struct passwd *pw = optind < argc ? getpwnam(argv[optind]) : getpwuid(me);
    if (pw == NULL) {
        fprintf(stderr, "passwd: no such user\n");
        return 1;
    }
    char name[64];
    snprintf(name, sizeof(name), "%s", pw->pw_name);
    if (me != 0 && (pw->pw_uid != me || lock)) {
        fprintf(stderr, "passwd: you may only change your own password\n");
        return 1;
    }
    if (lock) {
        if (account_set_password(name, NULL) != 0) {
            fprintf(stderr, "passwd: %s\n", strerror(errno));
            return 1;
        }
        printf("passwd: %s is locked\n", name);
        return 0;
    }
    char old[128], fresh[128], again[128];
    if (me != 0) {
        if (account_read_line("Current password: ", old, sizeof(old), true) != 0) return 1;
        bool ok = account_check(name, old);
        memset(old, 0, sizeof(old));
        if (!ok) {
            fprintf(stderr, "passwd: Authentication failure\n");
            return 1;
        }
    }
    if (account_read_line("New password: ", fresh, sizeof(fresh), true) != 0 ||
        account_read_line("Retype new password: ", again, sizeof(again), true) != 0) return 1;
    int result = 1;
    if (strcmp(fresh, again) != 0) fprintf(stderr, "passwd: the passwords do not match\n");
    else if (fresh[0] == '\0') fprintf(stderr, "passwd: an empty password is not allowed\n");
    else if (account_set_password(name, fresh) != 0) fprintf(stderr, "passwd: %s\n", strerror(errno));
    else {
        printf("passwd: password for %s changed\n", name);
        result = 0;
    }
    memset(fresh, 0, sizeof(fresh));
    memset(again, 0, sizeof(again));
    return result;
}
