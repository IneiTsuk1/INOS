/* User accounts, from /etc/passwd: one line per user,
   name:x:uid:gid:full name:home:shell. The password hashes are in
   /etc/shadow (shadow.h), which only root may read. */
#pragma once
#include "sys/types.h"

struct passwd {
    char *pw_name;
    char *pw_passwd;            /* "x": the hash is in /etc/shadow */
    uid_t pw_uid;
    gid_t pw_gid;
    char *pw_gecos;             /* the user's full name */
    char *pw_dir;               /* home directory */
    char *pw_shell;
};

/* Each returns a static struct (overwritten by the next call), or NULL. */
struct passwd *getpwnam(const char *name);
struct passwd *getpwuid(uid_t uid);

/* Every account in turn: setpwent starts again, endpwent closes the file. */
struct passwd *getpwent(void);
void setpwent(void);
void endpwent(void);
