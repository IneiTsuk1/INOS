/* chown USER[:GROUP] FILE...: give files to another user (and group),
   by name or number (item 71). Only root may give a file away; a file's
   owner may change only its group, to their own (chown :GROUP FILE). */
#include "libc.h"

static bool user_id(const char *text, uid_t *out) {
    char *end;
    unsigned long n = strtoul(text, &end, 10);
    if (*text && *end == '\0') { *out = (uid_t)n; return true; }
    struct passwd *pw = getpwnam(text);
    if (pw) *out = pw->pw_uid;
    return pw != NULL;
}

static bool group_id(const char *text, gid_t *out) {
    char *end;
    unsigned long n = strtoul(text, &end, 10);
    if (*text && *end == '\0') { *out = (gid_t)n; return true; }
    struct group *gr = getgrnam(text);
    if (gr) *out = gr->gr_gid;
    return gr != NULL;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: chown USER[:GROUP] FILE...\n");
        return 2;
    }
    char spec[128];
    snprintf(spec, sizeof(spec), "%s", argv[1]);
    char *colon = strchr(spec, ':');
    if (colon) *colon = '\0';
    uid_t uid = (uid_t)-1;
    gid_t gid = (gid_t)-1;
    if (spec[0] && !user_id(spec, &uid)) {
        fprintf(stderr, "chown: %s: no such user\n", spec);
        return 1;
    }
    if (colon && colon[1] && !group_id(colon + 1, &gid)) {
        fprintf(stderr, "chown: %s: no such group\n", colon + 1);
        return 1;
    }
    int status = 0;
    for (int i = 2; i < argc; i++) {
        if (chown(argv[i], uid, gid) != 0) {
            fprintf(stderr, "chown: %s: %s\n", argv[i], strerror(errno));
            status = 1;
        }
    }
    return status;
}
