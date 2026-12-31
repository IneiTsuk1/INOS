#include "modsig.h"
#include "module_key.h"
#include "rsa.h"
#include "string.h"
#include "../../user/lib/libc/sha256.h"         /* one SHA-256 for the kernel and the C library */

static const struct rsa_public_key module_key = { module_key_modulus, sizeof(module_key_modulus) };

const char *modsig_problem(const uint8_t *file, uint64_t size, uint64_t *elf_size) {
    struct modsig_trailer trailer;
    if (size < sizeof(trailer)) return "it is not signed";
    memcpy(&trailer, file + size - sizeof(trailer), sizeof(trailer));
    if (memcmp(trailer.magic, MODSIG_MAGIC, sizeof(trailer.magic)) != 0) return "it is not signed";
    uint64_t before = size - sizeof(trailer);
    if (trailer.signature_size != module_key.size || trailer.reserved != 0 || before < module_key.size) {
        return "its signature is damaged, or of another kind of key";
    }
    before -= module_key.size;

    struct sha256 hash;
    uint8_t digest[SHA256_SIZE];
    sha256_init(&hash);
    sha256_update(&hash, file, before);
    sha256_update(&hash, &trailer, sizeof(trailer));
    sha256_final(&hash, digest);
    if (!rsa_verify_sha256(&module_key, file + before, digest)) {
        return "its signature is wrong: it was changed, or signed with another key";
    }
    *elf_size = before;
    return NULL;
}
