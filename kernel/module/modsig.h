#pragma once
#include <stdint.h>

/* Signatures on kernel modules. tools/sign_module.py puts two things after the
   module's ELF file: the trailer below comes last, and before it the signature.
   What is signed is the ELF file followed by the trailer. */

#define MODSIG_MAGIC "INOSMOD1"         /* RSA, PKCS #1 v1.5, SHA-256 */

struct modsig_trailer {
    char magic[8];                      /* MODSIG_MAGIC, without its '\0' */
    uint32_t signature_size;            /* bytes */
    uint32_t reserved;                  /* 0 */
};

/* Is the module `file` of `size` bytes signed with the key this kernel was
   built with? NULL if so, and *elf_size is how much of it is the ELF file.
   Else what is wrong with it. */
const char *modsig_problem(const uint8_t *file, uint64_t size, uint64_t *elf_size);
