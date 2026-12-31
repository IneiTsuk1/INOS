/* inos's own helpers for the programs that deal with accounts: login, su,
   passwd and adduser (item 71). They keep the rules in one place. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "pwd.h"

/* Read one line from standard input, a byte at a time (so nothing after
   it is taken from a pipe that the next program will read), without the
   newline. -1 at the end of input or if it is too long. With `secret`,
   the terminal does not show what is typed. `prompt` goes to stderr. */
int account_read_line(const char *prompt, char *out, size_t size, bool secret);

/* Is `password` right for the account `name`? Root only (it reads
   /etc/shadow). False for a locked account ("!..." or "*"), and after a
   wrong one it waits a second, so guessing is slow. */
bool account_check(const char *name, const char *password);

/* Give the account `name` a new password (hashed with a new random salt),
   or lock it with `password` NULL. Rewrites /etc/shadow through a new
   file, so a crash cannot leave half of it. 0, or -1 with errno. Root only. */
int account_set_password(const char *name, const char *password);

/* Can an account be called this: a-z, 0-9, '_' and '-', from a letter or '_', at most 31? */
bool account_valid_name(const char *name);
/* Is it a person's: not root, nor one that only programs have? */
bool account_is_person(uid_t id);

/* Take the account out of /etc/passwd, /etc/shadow and /etc/group, each through a new
   file. Nobody can log in to it from the first of them on. 0, or -1 with errno. Root only. */
int account_remove(const char *name);

/* Become the user: group, then user id (the other way round root could no
   longer change its group), then their home directory and the HOME, USER,
   LOGNAME and SHELL variables. 0, or -1 with errno. */
int account_become(const struct passwd *pw);
