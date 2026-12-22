/* adduser NAME [FULL NAME]: make an account (item 71), as root. The user
   gets the next free id from 1000, a group of their own with the same
   name and number, a home directory /home/NAME, and /bin/sh. The account
   is locked until `passwd NAME` gives it a password. */
#include "libc.h"
#include "account.h"

static bool valid_name(const char *name) {
    if (!*name || strlen(name) > 31 || !(islower((unsigned char)*name) || *name == '_')) return false;
    for (const char *p = name; *p; p++) {
        if (!islower((unsigned char)*p) && !isdigit((unsigned char)*p) && *p != '_' && *p != '-') return false;
    }
    return true;
}

static int append(const char *path, const char *line) {
    FILE *f = fopen(path, "a");
    if (f == NULL) return -1;
    int ok = fputs(line, f) >= 0;
    return fclose(f) == 0 && ok ? 0 : -1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: adduser NAME [FULL NAME]\n");
        return 2;
    }
    const char *name = argv[1], *full = argc > 2 ? argv[2] : argv[1];
    if (geteuid() != 0) {
        fprintf(stderr, "adduser: only root can add users\n");
        return 1;
    }
    if (!valid_name(name) || strchr(full, ':') || strchr(full, '\n')) {
        fprintf(stderr, "adduser: %s: not a valid name (a-z, 0-9, _ and -)\n", name);
        return 1;
    }
    if (getpwnam(name) || getgrnam(name)) {
        fprintf(stderr, "adduser: %s exists already\n", name);
        return 1;
    }
    uid_t id = 1000;                            /* the first free id from 1000 */
    while (getpwuid(id) || getgrgid(id)) id++;

    char line[256], home[128];
    snprintf(home, sizeof(home), "/home/%s", name);
    snprintf(line, sizeof(line), "%s:x:%u:%u:%s:%s:/bin/sh\n", name, id, id, full, home);
    if (append("/etc/passwd", line) != 0) goto failed;
    snprintf(line, sizeof(line), "%s:x:%u:\n", name, id);
    if (append("/etc/group", line) != 0) goto failed;
    if (account_set_password(name, NULL) != 0) goto failed;      /* locked for now */
    if ((mkdir(home, 0755) != 0 && errno != EEXIST) || chown(home, id, id) != 0) goto failed;
    printf("adduser: %s (%u) added, home %s. Give it a password: passwd %s\n", name, id, home, name);
    return 0;
failed:
    fprintf(stderr, "adduser: %s\n", strerror(errno));
    return 1;
}
