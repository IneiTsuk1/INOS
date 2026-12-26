#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Checking RSA signatures (modsig.c). Only checking: the kernel never has
   a private key, so nothing here is secret and it need not take the same
   time for every number. */

#define RSA_MIN_SIZE 256                /* bytes: a 2048-bit key */
#define RSA_MAX_SIZE 512                /* ... and a 4096-bit one */
#define RSA_DIGEST_SIZE 32              /* SHA-256 */

struct rsa_public_key {
    const uint8_t *modulus;             /* biggest byte first, as OpenSSL prints it */
    size_t size;                        /* its bytes, a multiple of 8 */
};                                      /* the exponent is always 65537 */

/* Is `signature` (key->size bytes) the PKCS #1 v1.5 signature, by the owner of
   `key`, of something whose SHA-256 is `digest`? */
bool rsa_verify_sha256(const struct rsa_public_key *key, const uint8_t *signature,
                       const uint8_t digest[RSA_DIGEST_SIZE]);
