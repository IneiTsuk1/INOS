/* Who made this package, or this catalogue? Signatures, and the keys that this
   machine trusts (docs/packages.md).

   What is signed has two things behind it: the signature, and last the trailer
   below. The signature is over all that comes before it, and the trailer. A
   package stays a tar archive, because tar stops at the archive's end.
   tools/app_repository.py signs.

   Trusted is who has a public key in /etc/app-keys/NAME.pub, where only root
   can put one. NAME is what people see. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sha256.h"
#include "../../../kernel/security/crypto/rsa.h"              /* one RSA for the kernel and programs */

#define APPSIGN_KEYS    "/etc/app-keys"
#define APPSIGN_KEY_END ".pub"

/* What was signed: one cannot pass for the other. */
#define APPSIGN_PACKAGE "INOSAPP1"
#define APPSIGN_INDEX   "INOSREP1"

struct appsign_trailer {
    char magic[8];                      /* one of the two, without its '\0' */
    uint8_t key[8];                     /* how the key's id starts */
    uint32_t signature_size;            /* bytes */
    uint32_t reserved;                  /* 0 */
};

struct appsign_key {
    char name[32];
    uint8_t id[SHA256_SIZE];            /* the modulus's SHA-256 */
    uint8_t modulus[RSA_MAX_SIZE];
    size_t size;                        /* its bytes */
};

enum appsign {
    APPSIGN_GOOD,                       /* by a key that we trust */
    APPSIGN_NONE,                       /* not signed */
    APPSIGN_STRANGER,                   /* signed, by somebody we do not know */
    APPSIGN_BAD,                        /* changed after it was signed */
    APPSIGN_UNREADABLE,                 /* errno says why */
};

/* The key called `name`. False: there is none, or it is damaged. */
bool appsign_key(const char *name, struct appsign_key *out);
/* The trusted key whose id starts with these bytes. */
bool appsign_find(const uint8_t *id, size_t length, struct appsign_key *out);

/* Check an open file, from its start to its end; or what is in memory. If it is
   good, `by` is whose key it was and `content` how many bytes come before the signature. */
enum appsign appsign_check(int fd, const char *magic, struct appsign_key *by, uint64_t *content);
enum appsign appsign_check_memory(const void *data, size_t size, const char *magic, struct appsign_key *by, uint64_t *content);
