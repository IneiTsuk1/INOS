/* AES (FIPS 197) and its XTS mode (IEEE 1619), for encrypted disks (crypt.h). No
   tables and no branches that depend on the key or the data, so how long it takes
   says nothing about them. The kernel cannot use the processor's AES instructions:
   they work on registers that belong to the programs.
   It needs no kernel, so the unit tests run it (tests/unit/test_aes.c). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AES_BLOCK 16

struct aes_key {
    uint64_t round[15][8];          /* each round's key, as aes.c wants it */
    int rounds;                     /* 10 or 14 */
};

/* `bytes`: 16 or 32. False for another size. */
bool aes_set_key(struct aes_key *k, const uint8_t *key, size_t bytes);

/* Four blocks at once, in place. */
void aes_encrypt4(const struct aes_key *k, uint8_t blocks[4 * AES_BLOCK]);
void aes_decrypt4(const struct aes_key *k, uint8_t blocks[4 * AES_BLOCK]);

/* XTS: two keys, the first for the data and the second for where it is. */
struct aes_xts {
    struct aes_key data, tweak;
};

/* `bytes`: both keys together, 32 or 64. */
bool aes_xts_set_key(struct aes_xts *x, const uint8_t *key, size_t bytes);

/* One disk sector of `bytes` (a multiple of 16), in place. `number` is its own: with
   "plain64", its place on the disk. */
void aes_xts_sector(const struct aes_xts *x, bool encrypt, uint64_t number, uint8_t *data, size_t bytes);
