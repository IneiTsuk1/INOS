/* /etc/passwd, /etc/group and /etc/shadow (item 71). Each is a text file
   of lines split at ':'. Lookups read the file each time: they are rare,
   and the file may change (passwd, adduser) while a program runs. */
#include <stdbool.h>
#include "pwd.h"
#include "grp.h"
#include "shadow.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "errno.h"

#define LINE_SIZE 512
#define MEMBERS_MAX 32

/* Split `line` at ':' into at most `max` fields; how many there were. */
static int split(char *line, char **fields, int max) {
    line[strcspn(line, "\n")] = '\0';
    int n = 0;
    char *p = line;
    while (n < max) {
        fields[n++] = p;
        p = strchr(p, ':');
        if (p == NULL) break;
        *p++ = '\0';
    }
    return n;
}

/* A number field; false if it is not one. */
static bool number(const char *text, uint32_t *out) {
    char *end;
    if (*text == '\0') return false;
    unsigned long value = strtoul(text, &end, 10);
    if (*end != '\0' || value > UINT32_MAX) return false;
    *out = (uint32_t)value;
    return true;
}

/* ---- passwd ---- */

static FILE *pw_file;
static char pw_line[LINE_SIZE];
static struct passwd pw;

static bool parse_passwd(char *line) {
    char *f[7];
    if (split(line, f, 7) != 7 || !number(f[2], &pw.pw_uid) || !number(f[3], &pw.pw_gid)) return false;
    pw.pw_name = f[0];
    pw.pw_passwd = f[1];
    pw.pw_gecos = f[4];
    pw.pw_dir = f[5];
    pw.pw_shell = f[6];
    return true;
}

void setpwent(void) {
    if (pw_file) rewind(pw_file);
}

void endpwent(void) {
    if (pw_file) fclose(pw_file);
    pw_file = NULL;
}

struct passwd *getpwent(void) {
    if (pw_file == NULL && (pw_file = fopen("/etc/passwd", "r")) == NULL) return NULL;
    while (fgets(pw_line, sizeof(pw_line), pw_file)) {
        if (pw_line[0] != '#' && parse_passwd(pw_line)) return &pw;
    }
    return NULL;
}

/* The first account that `match` accepts. */
static struct passwd *find_user(bool (*match)(const struct passwd *, const void *), const void *key) {
    FILE *f = fopen("/etc/passwd", "r");
    if (f == NULL) return NULL;
    struct passwd *found = NULL;
    while (!found && fgets(pw_line, sizeof(pw_line), f)) {
        if (pw_line[0] != '#' && parse_passwd(pw_line) && match(&pw, key)) found = &pw;
    }
    fclose(f);
    return found;
}

static bool name_is(const struct passwd *p, const void *name) {
    return strcmp(p->pw_name, name) == 0;
}

static bool uid_is(const struct passwd *p, const void *uid) {
    return p->pw_uid == *(const uid_t *)uid;
}

struct passwd *getpwnam(const char *name) {
    return find_user(name_is, name);
}

struct passwd *getpwuid(uid_t uid) {
    return find_user(uid_is, &uid);
}

/* ---- group ---- */

static char gr_line[LINE_SIZE];
static char *gr_members[MEMBERS_MAX + 1];
static struct group gr;

static bool parse_group(char *line) {
    char *f[4];
    int n = split(line, f, 4);
    if (n < 3 || !number(f[2], &gr.gr_gid)) return false;
    gr.gr_name = f[0];
    gr.gr_passwd = f[1];
    int m = 0;
    char *p = n == 4 ? f[3] : "";
    while (*p && m < MEMBERS_MAX) {
        gr_members[m++] = p;
        p = strchr(p, ',');
        if (p == NULL) break;
        *p++ = '\0';
    }
    gr_members[m] = NULL;
    gr.gr_mem = gr_members;
    return true;
}

static struct group *find_group(const char *name, gid_t gid) {
    FILE *f = fopen("/etc/group", "r");
    if (f == NULL) return NULL;
    struct group *found = NULL;
    while (!found && fgets(gr_line, sizeof(gr_line), f)) {
        if (gr_line[0] == '#' || !parse_group(gr_line)) continue;
        if (name ? strcmp(gr.gr_name, name) == 0 : gr.gr_gid == gid) found = &gr;
    }
    fclose(f);
    return found;
}

struct group *getgrnam(const char *name) {
    return find_group(name, 0);
}

struct group *getgrgid(gid_t gid) {
    return find_group(NULL, gid);
}

/* ---- shadow ---- */

static char sp_line[LINE_SIZE];
static struct spwd sp;

static long field_number(const char *text) {
    return *text ? strtol(text, NULL, 10) : -1;
}

struct spwd *getspnam(const char *name) {
    FILE *f = fopen("/etc/shadow", "r");
    if (f == NULL) return NULL;                 /* errno: EACCES for anyone but root */
    struct spwd *found = NULL;
    while (!found && fgets(sp_line, sizeof(sp_line), f)) {
        char *fields[9];
        int n = split(sp_line, fields, 9);
        if (n < 2 || strcmp(fields[0], name) != 0) continue;
        sp.sp_namp = fields[0];
        sp.sp_pwdp = fields[1];
        sp.sp_lstchg = n > 2 ? field_number(fields[2]) : -1;
        sp.sp_min = n > 3 ? field_number(fields[3]) : -1;
        sp.sp_max = n > 4 ? field_number(fields[4]) : -1;
        sp.sp_warn = n > 5 ? field_number(fields[5]) : -1;
        sp.sp_inact = n > 6 ? field_number(fields[6]) : -1;
        sp.sp_expire = n > 7 ? field_number(fields[7]) : -1;
        sp.sp_flag = 0;
        found = &sp;
    }
    fclose(f);
    if (found == NULL) errno = ENOENT;
    return found;
}
