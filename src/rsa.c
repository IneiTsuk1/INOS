#include "rsa.h"
#include "string.h"

/* Numbers are arrays of 64-bit limbs, smallest first. */
#define MAX_LIMBS (RSA_MAX_SIZE / 8)

static void from_bytes(uint64_t *out, const uint8_t *bytes, size_t limbs) {
    for (size_t i = 0; i < limbs; i++) {
        const uint8_t *p = bytes + (limbs - 1 - i) * 8;
        uint64_t v = 0;
        for (int k = 0; k < 8; k++) v = v << 8 | p[k];
        out[i] = v;
    }
}

static void to_bytes(uint8_t *bytes, const uint64_t *number, size_t limbs) {
    for (size_t i = 0; i < limbs; i++) {
        uint8_t *p = bytes + (limbs - 1 - i) * 8;
        for (int k = 0; k < 8; k++) p[k] = (uint8_t)(number[i] >> (56 - 8 * k));
    }
}

static bool less_than(const uint64_t *a, const uint64_t *b, size_t limbs) {
    for (size_t i = limbs; i-- > 0;) {
        if (a[i] != b[i]) return a[i] < b[i];
    }
    return false;
}

static void subtract(uint64_t *a, const uint64_t *b, size_t limbs) {
    uint64_t borrow = 0;
    for (size_t i = 0; i < limbs; i++) {
        unsigned __int128 d = (unsigned __int128)a[i] - b[i] - borrow;
        a[i] = (uint64_t)d;
        borrow = (uint64_t)(d >> 64) & 1;
    }
}

/* a = 2a mod n, for a < n. */
static void double_mod(uint64_t *a, const uint64_t *n, size_t limbs) {
    uint64_t carry = 0;
    for (size_t i = 0; i < limbs; i++) {
        uint64_t top = a[i] >> 63;
        a[i] = a[i] << 1 | carry;
        carry = top;
    }
    if (carry || !less_than(a, n, limbs)) subtract(a, n, limbs);
}

/* Montgomery multiplication: out = a * b / R mod n, where R = 2^(64 * limbs),
   for a, b < n. It never divides: each round adds the multiple of n that
   makes the lowest limb 0, and drops that limb. `inverse` is -1/n mod 2^64.
   `out` may be a or b. */
static void multiply(uint64_t *out, const uint64_t *a, const uint64_t *b, const uint64_t *n,
                     uint64_t inverse, size_t limbs) {
    uint64_t t[MAX_LIMBS + 2] = { 0 };
    for (size_t i = 0; i < limbs; i++) {
        unsigned __int128 sum = 0;
        for (size_t j = 0; j < limbs; j++) {
            sum += (unsigned __int128)a[j] * b[i] + t[j];
            t[j] = (uint64_t)sum;
            sum >>= 64;
        }
        sum += t[limbs];
        t[limbs] = (uint64_t)sum;
        t[limbs + 1] = (uint64_t)(sum >> 64);

        uint64_t m = t[0] * inverse;
        sum = ((unsigned __int128)m * n[0] + t[0]) >> 64;
        for (size_t j = 1; j < limbs; j++) {
            sum += (unsigned __int128)m * n[j] + t[j];
            t[j - 1] = (uint64_t)sum;
            sum >>= 64;
        }
        sum += t[limbs];
        t[limbs - 1] = (uint64_t)sum;
        t[limbs] = t[limbs + 1] + (uint64_t)(sum >> 64);
    }
    if (t[limbs] || !less_than(t, n, limbs)) subtract(t, n, limbs);
    memcpy(out, t, limbs * 8);
}

/* What stands in front of the digest: the ASN.1 for "a SHA-256 digest". */
static const uint8_t digest_info[] = {
    0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01,
    0x05, 0x00, 0x04, 0x20,
};

bool rsa_verify_sha256(const struct rsa_public_key *key, const uint8_t *signature,
                       const uint8_t digest[RSA_DIGEST_SIZE]) {
    if (key->size < RSA_MIN_SIZE || key->size > RSA_MAX_SIZE || key->size % 8 != 0) return false;
    size_t limbs = key->size / 8;
    uint64_t n[MAX_LIMBS] = { 0 }, s[MAX_LIMBS] = { 0 }, x[MAX_LIMBS], square[MAX_LIMBS] = { 1 };
    from_bytes(n, key->modulus, limbs);
    from_bytes(s, signature, limbs);
    /* The method needs an odd modulus, and all of its bits used. */
    if (!(n[0] & 1) || !(n[limbs - 1] >> 63) || !less_than(s, n, limbs)) return false;

    uint64_t inverse = 1;               /* 1/n mod 2^64: each step doubles the right bits */
    for (int i = 0; i < 6; i++) inverse *= 2 - n[0] * inverse;
    inverse = -inverse;

    for (size_t i = 0; i < 2 * 64 * limbs; i++) double_mod(square, n, limbs);     /* R * R mod n */

    /* x = s^65537: 16 squarings of s * R, and once more s, which also takes the R out. */
    multiply(x, s, square, n, inverse, limbs);
    for (int i = 0; i < 16; i++) multiply(x, x, x, n, inverse, limbs);
    multiply(x, x, s, n, inverse, limbs);

    /* It must be exactly 00 01 FF ... FF 00, the ASN.1 and the digest. Making
       that and comparing all of it leaves no room for the forgeries that a
       parser of the padding can be talked into. */
    uint8_t got[RSA_MAX_SIZE], want[RSA_MAX_SIZE];
    size_t tail = sizeof(digest_info) + RSA_DIGEST_SIZE;
    to_bytes(got, x, limbs);
    memset(want, 0xFF, key->size);
    want[0] = 0;
    want[1] = 1;
    want[key->size - tail - 1] = 0;
    memcpy(want + key->size - tail, digest_info, sizeof(digest_info));
    memcpy(want + key->size - RSA_DIGEST_SIZE, digest, RSA_DIGEST_SIZE);
    return memcmp(got, want, key->size) == 0;
}
