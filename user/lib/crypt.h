/* Password hashes, as /etc/shadow keeps them (item 71). */
#pragma once

/* Hash `key` with `setting`, which names the method and the salt, and
   returns the whole result (method, salt and hash) in a static buffer,
   or NULL. inos knows one method, SHA-256-crypt: "$5$SALT" or
   "$5$rounds=N$SALT", as glibc and `openssl passwd -5` make them. Passing
   a stored hash as `setting` hashes with its salt: the password is right
   if the result is the same string. */
char *crypt(const char *key, const char *setting);

/* A new setting with a random 16-character salt, for crypt(): what
   passwd does when it sets a password. NULL if no random bytes. */
char *crypt_new_setting(void);

/* Compare two strings in a time that does not depend on where they
   differ, so a wrong guess says nothing about how close it was. */
int crypt_equal(const char *a, const char *b);
