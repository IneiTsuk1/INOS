/* Groups, from /etc/group: name:x:gid:member,member,... */
#pragma once
#include "sys/types.h"

struct group {
    char *gr_name;
    char *gr_passwd;
    gid_t gr_gid;
    char **gr_mem;              /* the members' names, ending with NULL */
};

struct group *getgrnam(const char *name);
struct group *getgrgid(gid_t gid);
