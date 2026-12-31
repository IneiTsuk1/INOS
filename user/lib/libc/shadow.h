/* Password hashes, from /etc/shadow (readable by root only):
   name:hash:last change:min:max:warn:inactive:expire:
   inos uses the first two fields; the rest are kept as they are. A hash
   of "!" or "*" (or anything starting with "!") locks the account. */
#pragma once

struct spwd {
    char *sp_namp;
    char *sp_pwdp;
    long sp_lstchg, sp_min, sp_max, sp_warn, sp_inact, sp_expire;
    unsigned long sp_flag;
};

/* A static struct (overwritten by the next call), or NULL (no such user,
   or the caller may not read /etc/shadow: errno says which). */
struct spwd *getspnam(const char *name);
