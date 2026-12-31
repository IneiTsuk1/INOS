/* What LUKS disks turn a passphrase into a key with. All of it is checked against
   cryptsetup by tests/fstest.py. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HASH_MOST 64

/* "sha1", "sha256" or "sha512", as a LUKS header names it. NULL for another. */
struct hash_kind {
    const char *name;
    size_t bytes, block;
    void (*begin)(void *state);
    void (*add)(void *state, const void *data, size_t length);
    void (*end)(void *state, uint8_t *out);
};
const struct hash_kind *hash_find(const char *name);

void hash_all(const struct hash_kind *h, const void *data, size_t length, uint8_t *out);

/* PBKDF2 (RFC 8018) with HMAC. */
void pbkdf2(const struct hash_kind *h, const void *secret, size_t secret_length, const uint8_t *salt, size_t salt_length,
            uint32_t times, uint8_t *out, size_t length);

/* Argon2 (RFC 9106), which needs `kib` KiB of memory. False if there is not as much,
   or for numbers that it does not allow. */
enum argon2_kind { ARGON2I = 1, ARGON2ID = 2 };
bool argon2(enum argon2_kind kind, uint32_t times, uint32_t kib, uint32_t lanes, const void *secret, size_t secret_length,
            const uint8_t *salt, size_t salt_length, uint8_t *out, size_t length);

/* Overwrite with zeros, also when nobody reads it afterwards. */
void wipe(void *p, size_t length);
