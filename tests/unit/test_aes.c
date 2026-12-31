/* AES and XTS (kernel/security/crypto/aes.c): the examples of FIPS 197, and sectors that OpenSSL
   encrypted. */
#include "unit.h"
#include "aes.h"
#include "string.h"

static void one(size_t key_bytes, const uint8_t want[AES_BLOCK]) {
    struct aes_key k;
    uint8_t key[32], plain[4 * AES_BLOCK], data[4 * AES_BLOCK];
    for (int i = 0; i < 32; i++) key[i] = (uint8_t)i;
    for (int i = 0; i < 4 * AES_BLOCK; i++) plain[i] = (uint8_t)(i % AES_BLOCK * 0x11);
    plain[AES_BLOCK] ^= 1;                      /* the four do not mix */
    memcpy(data, plain, sizeof(data));
    CHECK(aes_set_key(&k, key, key_bytes));
    aes_encrypt4(&k, data);
    CHECK(memcmp(data, want, AES_BLOCK) == 0);
    CHECK(memcmp(data + AES_BLOCK, want, AES_BLOCK) != 0);
    CHECK(memcmp(data + 2 * AES_BLOCK, want, AES_BLOCK) == 0);
    CHECK(memcmp(data + 3 * AES_BLOCK, want, AES_BLOCK) == 0);
    aes_decrypt4(&k, data);
    CHECK(memcmp(data, plain, sizeof(data)) == 0);
}

TEST(aes) {
    static const uint8_t want128[AES_BLOCK] = { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };
    static const uint8_t want256[AES_BLOCK] = { 0x8e, 0xa2, 0xb7, 0xca, 0x51, 0x67, 0x45, 0xbf, 0xea, 0xfc, 0x49, 0x90, 0x4b, 0x49, 0x60, 0x89 };
    one(16, want128);
    one(32, want256);
    struct aes_key k;
    uint8_t key[32] = { 0 };
    CHECK(!aes_set_key(&k, key, 24));
    CHECK(!aes_set_key(&k, key, 0));
}

TEST(aes_xts) {
    static const uint8_t first[AES_BLOCK] = { 0x1a, 0xd4, 0xaa, 0xec, 0xba, 0x80, 0x50, 0xa2, 0xcd, 0xaa, 0xa7, 0x32, 0x7f, 0xec, 0x9b, 0xf4 };
    static const uint8_t last[AES_BLOCK] = { 0x37, 0x5c, 0x22, 0xde, 0x99, 0x4b, 0x43, 0x9a, 0x13, 0x67, 0x05, 0x32, 0xc9, 0x4c, 0x0e, 0xfc };
    struct aes_xts x;
    uint8_t key[64], plain[512], data[512];
    for (int i = 0; i < 64; i++) key[i] = (uint8_t)i;
    for (int i = 0; i < 512; i++) plain[i] = (uint8_t)i;
    memcpy(data, plain, sizeof(data));
    CHECK(aes_xts_set_key(&x, key, sizeof(key)));
    aes_xts_sector(&x, true, 0x123456789a, data, sizeof(data));
    CHECK(memcmp(data, first, AES_BLOCK) == 0);
    CHECK(memcmp(data + sizeof(data) - AES_BLOCK, last, AES_BLOCK) == 0);
    aes_xts_sector(&x, false, 0x123456789a, data, sizeof(data));
    CHECK(memcmp(data, plain, sizeof(data)) == 0);
    /* The example 1 of IEEE 1619: 32 bytes, all of it zeros. */
    static const uint8_t small[32] = {
        0x91, 0x7c, 0xf6, 0x9e, 0xbd, 0x68, 0xb2, 0xec, 0x9b, 0x9f, 0xe9, 0xa3, 0xea, 0xdd, 0xa6, 0x92,
        0xcd, 0x43, 0xd2, 0xf5, 0x95, 0x98, 0xed, 0x85, 0x8c, 0x02, 0xc2, 0x65, 0x2f, 0xbf, 0x92, 0x2e,
    };
    memset(key, 0, sizeof(key));
    memset(data, 0, sizeof(data));
    CHECK(aes_xts_set_key(&x, key, 32));
    aes_xts_sector(&x, true, 0, data, 32);
    CHECK(memcmp(data, small, sizeof(small)) == 0);
    CHECK(!aes_xts_set_key(&x, key, 48));
}
