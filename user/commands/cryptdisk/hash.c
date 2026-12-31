#include "hash.h"
#include "sha256.h"
#include "libc.h"

void wipe(void *p, size_t length) {
    memset(p, 0, length);
    __asm__ volatile("" : : "r"(p) : "memory");
}

/* ---- SHA-1 and SHA-512 (FIPS 180-4) ------------------------------------------------ */

struct sha {
    union { uint32_t small[5]; uint64_t big[8]; } h;
    uint64_t length;
    uint8_t block[128];
};

static uint32_t left(uint32_t x, int n) { return x << n | x >> (32 - n); }
static uint64_t right(uint64_t x, int n) { return x >> n | x << (64 - n); }

static void sha1_block(struct sha *s) {
    uint32_t w[80], *h = s->h.small, a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 16; i++) {
        const uint8_t *p = s->block + 4 * i;
        w[i] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    }
    for (int i = 16; i < 80; i++) w[i] = left(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) {
        uint32_t f = i < 20 ? (b & c) | (~b & d) : i >= 40 && i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
        static const uint32_t k[] = { 0x5A827999, 0x6ED9EBA1, 0x8F1BBCDC, 0xCA62C1D6 };
        uint32_t t = left(a, 5) + f + e + k[i / 20] + w[i];
        e = d;
        d = c;
        c = left(b, 30);
        b = a;
        a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

static const uint64_t K512[80] = {
    0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc, 0x3956c25bf348b538,
    0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118, 0xd807aa98a3030242, 0x12835b0145706fbe,
    0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2, 0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235,
    0xc19bf174cf692694, 0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
    0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5, 0x983e5152ee66dfab,
    0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4, 0xc6e00bf33da88fc2, 0xd5a79147930aa725,
    0x06ca6351e003826f, 0x142929670a0e6e70, 0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed,
    0x53380d139d95b3df, 0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
    0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30, 0xd192e819d6ef5218,
    0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8, 0x19a4c116b8d2d0c8, 0x1e376c085141ab53,
    0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8, 0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373,
    0x682e6ff3d6b2b8a3, 0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
    0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b, 0xca273eceea26619c,
    0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178, 0x06f067aa72176fba, 0x0a637dc5a2c898a6,
    0x113f9804bef90dae, 0x1b710b35131c471b, 0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc,
    0x431d67c49c100d4c, 0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817,
};

static void sha512_block(struct sha *s) {
    uint64_t w[80], v[8];
    for (int i = 0; i < 16; i++) {
        w[i] = 0;
        for (int k = 0; k < 8; k++) w[i] = w[i] << 8 | s->block[8 * i + k];
    }
    for (int i = 16; i < 80; i++) {
        uint64_t a = w[i - 15], b = w[i - 2];
        w[i] = w[i - 16] + (right(a, 1) ^ right(a, 8) ^ a >> 7) + w[i - 7] + (right(b, 19) ^ right(b, 61) ^ b >> 6);
    }
    memcpy(v, s->h.big, sizeof(v));
    for (int i = 0; i < 80; i++) {
        uint64_t a = v[0], e = v[4];
        uint64_t t = v[7] + (right(e, 14) ^ right(e, 18) ^ right(e, 41)) + ((e & v[5]) ^ (~e & v[6])) + K512[i] + w[i];
        uint64_t u = (right(a, 28) ^ right(a, 34) ^ right(a, 39)) + ((a & v[1]) ^ (a & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof(v[0]));
        v[4] += t;
        v[0] = t + u;
    }
    for (int i = 0; i < 8; i++) s->h.big[i] += v[i];
}

static void sha_add(struct sha *s, const uint8_t *data, size_t length, size_t block, void (*work)(struct sha *)) {
    while (length > 0) {
        size_t used = s->length % block, n = block - used;
        if (n > length) n = length;
        memcpy(s->block + used, data, n);
        s->length += n;
        data += n;
        length -= n;
        if (used + n == block) work(s);
    }
}

/* 1, zeros, and the length in bits in the last 8 bytes. */
static void sha_end(struct sha *s, size_t block, void (*work)(struct sha *)) {
    uint64_t bits = s->length * 8;
    size_t used = s->length % block;
    s->block[used++] = 0x80;
    if (used > block - block / 8) {
        memset(s->block + used, 0, block - used);
        work(s);
        used = 0;
    }
    memset(s->block + used, 0, block - used);
    for (int i = 0; i < 8; i++) s->block[block - 1 - i] = (uint8_t)(bits >> 8 * i);
    work(s);
}

static void sha1_begin(void *state) {
    struct sha *s = state;
    static const uint32_t start[] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    memcpy(s->h.small, start, sizeof(start));
    s->length = 0;
}
static void sha1_add(void *s, const void *data, size_t length) { sha_add(s, data, length, 64, sha1_block); }
static void sha1_end(void *state, uint8_t *out) {
    struct sha *s = state;
    sha_end(s, 64, sha1_block);
    for (int i = 0; i < 20; i++) out[i] = (uint8_t)(s->h.small[i / 4] >> (24 - 8 * (i % 4)));
}

static void sha512_begin(void *state) {
    struct sha *s = state;
    static const uint64_t start[] = { 0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
                                      0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179 };
    memcpy(s->h.big, start, sizeof(start));
    s->length = 0;
}
static void sha512_add(void *s, const void *data, size_t length) { sha_add(s, data, length, 128, sha512_block); }
static void sha512_end(void *state, uint8_t *out) {
    struct sha *s = state;
    sha_end(s, 128, sha512_block);
    for (int i = 0; i < 64; i++) out[i] = (uint8_t)(s->h.big[i / 8] >> (56 - 8 * (i % 8)));
}

static void sha256_begin(void *s) { sha256_init(s); }
static void sha256_add(void *s, const void *data, size_t length) { sha256_update(s, data, length); }
static void sha256_end(void *s, uint8_t *out) { sha256_final(s, out); }

union state { struct sha sha; struct sha256 sha256; };

const struct hash_kind *hash_find(const char *name) {
    static const struct hash_kind kinds[] = {
        { "sha256", 32, 64, sha256_begin, sha256_add, sha256_end },
        { "sha512", 64, 128, sha512_begin, sha512_add, sha512_end },
        { "sha1", 20, 64, sha1_begin, sha1_add, sha1_end },
    };
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) if (strcmp(kinds[i].name, name) == 0) return &kinds[i];
    return NULL;
}

void hash_all(const struct hash_kind *h, const void *data, size_t length, uint8_t *out) {
    union state s;
    h->begin(&s);
    h->add(&s, data, length);
    h->end(&s, out);
}

/* ---- PBKDF2 ------------------------------------------------------------------------------ */

void pbkdf2(const struct hash_kind *h, const void *secret, size_t secret_length, const uint8_t *salt, size_t salt_length,
            uint32_t times, uint8_t *out, size_t length) {
    uint8_t key[128] = { 0 }, u[HASH_MOST], sum[HASH_MOST];
    union state inner, outer, s;            /* both after their first block, which is the same each time */
    if (secret_length > h->block) hash_all(h, secret, secret_length, key);
    else memcpy(key, secret, secret_length);
    for (size_t i = 0; i < h->block; i++) key[i] ^= 0x36;
    h->begin(&inner);
    h->add(&inner, key, h->block);
    for (size_t i = 0; i < h->block; i++) key[i] ^= 0x36 ^ 0x5C;
    h->begin(&outer);
    h->add(&outer, key, h->block);
    for (uint32_t part = 1; length > 0; part++) {
        uint8_t number[4] = { (uint8_t)(part >> 24), (uint8_t)(part >> 16), (uint8_t)(part >> 8), (uint8_t)part };
        for (uint32_t i = 0; i < times; i++) {
            s = inner;
            if (i == 0) {
                h->add(&s, salt, salt_length);
                h->add(&s, number, 4);
            } else {
                h->add(&s, u, h->bytes);
            }
            h->end(&s, u);
            s = outer;
            h->add(&s, u, h->bytes);
            h->end(&s, u);
            for (size_t k = 0; k < h->bytes; k++) sum[k] = (uint8_t)((i ? sum[k] : 0) ^ u[k]);
        }
        size_t n = length < h->bytes ? length : h->bytes;
        memcpy(out, sum, n);
        out += n;
        length -= n;
    }
    wipe(key, sizeof(key));
    wipe(u, sizeof(u));
    wipe(sum, sizeof(sum));
    wipe(&s, sizeof(s));
    wipe(&inner, sizeof(inner));
    wipe(&outer, sizeof(outer));
}
