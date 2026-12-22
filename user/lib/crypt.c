/* SHA-256-crypt, from Ulrich Drepper's specification ("Unix crypt using
   SHA-256 and SHA-512", 2007), the "$5$" method of glibc. It stretches
   the password through thousands of rounds of SHA-256, mixing in the
   salt, so that each guess costs an attacker the same work. */
#include <stdbool.h>
#include "crypt.h"
#include "sha256.h"
#include "stdlib.h"
#include "string.h"
#include "sys/random.h"

#define ROUNDS_DEFAULT 5000
#define ROUNDS_MIN     1000
#define ROUNDS_MAX     999999999
#define SALT_MAX       16

static const char itoa64[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

static char *put64(char *p, unsigned b2, unsigned b1, unsigned b0, int n) {
    unsigned w = b2 << 16 | b1 << 8 | b0;
    while (n-- > 0) {
        *p++ = itoa64[w & 0x3F];
        w >>= 6;
    }
    return p;
}

/* `length` bytes of `digest` repeated, for P' and S'. */
static void repeat(uint8_t *out, const uint8_t *digest, size_t length) {
    for (size_t i = 0; i < length; i++) out[i] = digest[i % SHA256_SIZE];
}

char *crypt(const char *key, const char *setting) {
    static char result[3 + 17 + 10 + SALT_MAX + 1 + 43 + 1];
    if (key == NULL || setting == NULL || strncmp(setting, "$5$", 3) != 0) return NULL;
    const char *salt = setting + 3;
    unsigned long rounds = ROUNDS_DEFAULT;
    bool custom_rounds = false;
    if (strncmp(salt, "rounds=", 7) == 0) {
        char *end;
        rounds = strtoul(salt + 7, &end, 10);
        if (*end != '$' || end == salt + 7) return NULL;
        if (rounds < ROUNDS_MIN) rounds = ROUNDS_MIN;
        if (rounds > ROUNDS_MAX) rounds = ROUNDS_MAX;
        salt = end + 1;
        custom_rounds = true;
    }
    size_t salt_length = 0;
    while (salt_length < SALT_MAX && salt[salt_length] && salt[salt_length] != '$') salt_length++;
    size_t key_length = strlen(key);
    if (key_length > 4096) return NULL;

    uint8_t a[SHA256_SIZE], b[SHA256_SIZE], dp[SHA256_SIZE], ds[SHA256_SIZE], c[SHA256_SIZE];
    struct sha256 s;

    /* B = H(key salt key) */
    sha256_init(&s);
    sha256_update(&s, key, key_length);
    sha256_update(&s, salt, salt_length);
    sha256_update(&s, key, key_length);
    sha256_final(&s, b);

    /* A = H(key salt B-repeated-to-key-length, then B or key per bit of the length) */
    sha256_init(&s);
    sha256_update(&s, key, key_length);
    sha256_update(&s, salt, salt_length);
    size_t n;
    for (n = key_length; n > SHA256_SIZE; n -= SHA256_SIZE) sha256_update(&s, b, SHA256_SIZE);
    sha256_update(&s, b, n);
    for (n = key_length; n > 0; n >>= 1) {
        if (n & 1) sha256_update(&s, b, SHA256_SIZE);
        else sha256_update(&s, key, key_length);
    }
    sha256_final(&s, a);

    /* P' from H(key repeated key-length times); S' from H(salt repeated 16 + A[0] times) */
    sha256_init(&s);
    for (size_t i = 0; i < key_length; i++) sha256_update(&s, key, key_length);
    sha256_final(&s, dp);
    sha256_init(&s);
    for (unsigned i = 0; i < 16u + a[0]; i++) sha256_update(&s, salt, salt_length);
    sha256_final(&s, ds);
    uint8_t *p_bytes = malloc(key_length ? key_length : 1);
    uint8_t s_bytes[SALT_MAX];
    if (p_bytes == NULL) return NULL;
    repeat(p_bytes, dp, key_length);
    repeat(s_bytes, ds, salt_length);

    /* The rounds. */
    memcpy(c, a, SHA256_SIZE);
    for (unsigned long i = 0; i < rounds; i++) {
        sha256_init(&s);
        if (i & 1) sha256_update(&s, p_bytes, key_length);
        else sha256_update(&s, c, SHA256_SIZE);
        if (i % 3) sha256_update(&s, s_bytes, salt_length);
        if (i % 7) sha256_update(&s, p_bytes, key_length);
        if (i & 1) sha256_update(&s, c, SHA256_SIZE);
        else sha256_update(&s, p_bytes, key_length);
        sha256_final(&s, c);
    }
    memset(p_bytes, 0, key_length);
    free(p_bytes);
    memset(dp, 0, sizeof(dp));

    char *out = result;
    memcpy(out, "$5$", 3);
    out += 3;
    if (custom_rounds) {
        char number[16];
        int digits = 0;
        unsigned long r = rounds;
        do { number[digits++] = (char)('0' + r % 10); r /= 10; } while (r);
        memcpy(out, "rounds=", 7);
        out += 7;
        while (digits > 0) *out++ = number[--digits];
        *out++ = '$';
    }
    memcpy(out, salt, salt_length);
    out += salt_length;
    *out++ = '$';
    out = put64(out, c[0], c[10], c[20], 4);
    out = put64(out, c[21], c[1], c[11], 4);
    out = put64(out, c[12], c[22], c[2], 4);
    out = put64(out, c[3], c[13], c[23], 4);
    out = put64(out, c[24], c[4], c[14], 4);
    out = put64(out, c[15], c[25], c[5], 4);
    out = put64(out, c[6], c[16], c[26], 4);
    out = put64(out, c[27], c[7], c[17], 4);
    out = put64(out, c[18], c[28], c[8], 4);
    out = put64(out, c[9], c[19], c[29], 4);
    out = put64(out, 0, c[31], c[30], 3);
    *out = '\0';
    memset(c, 0, sizeof(c));
    return result;
}

char *crypt_new_setting(void) {
    static char setting[3 + SALT_MAX + 1];
    uint8_t bytes[SALT_MAX];
    if (getrandom(bytes, sizeof(bytes), 0) != (ssize_t)sizeof(bytes)) return NULL;
    memcpy(setting, "$5$", 3);
    for (int i = 0; i < SALT_MAX; i++) setting[3 + i] = itoa64[bytes[i] & 0x3F];
    setting[3 + SALT_MAX] = '\0';
    return setting;
}

int crypt_equal(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    unsigned char diff = la != lb;
    for (size_t i = 0; i < la; i++) diff |= (unsigned char)(a[i] ^ b[i < lb ? i : 0]);
    return diff == 0;
}
