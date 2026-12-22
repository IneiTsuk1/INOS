/* strtod: text to the nearest double, correctly rounded (ties to even).
   A first guess comes from x87 long double arithmetic; then it is
   checked against the exact value with big integers, moving one step at
   a time to the neighbour that is nearer. Hex ("0x1.8p3"), "inf" and
   "nan" too. */
#include "libc.h"

#define KEEP_DIGITS 800             /* more than any halfway point needs */
#define LIMBS 260                   /* 32-bit limbs: 8320 bits */

struct big {
    uint32_t limb[LIMBS];           /* least significant first */
    int count;
};

static void big_set(struct big *b, uint64_t v) {
    b->count = 0;
    while (v) {
        b->limb[b->count++] = (uint32_t)v;
        v >>= 32;
    }
}

static void big_mul_add(struct big *b, uint32_t factor, uint32_t add) {
    uint64_t carry = add;
    for (int i = 0; i < b->count; i++) {
        uint64_t v = (uint64_t)b->limb[i] * factor + carry;
        b->limb[i] = (uint32_t)v;
        carry = v >> 32;
    }
    if (carry && b->count < LIMBS) b->limb[b->count++] = (uint32_t)carry;
}

static void big_shift(struct big *b, int bits) {
    if (b->count == 0 || bits <= 0) return;
    int words = bits / 32, rest = bits % 32;
    if (b->count + words + 1 > LIMBS) return;   /* never, with the limits on exponents */
    b->limb[b->count] = 0;
    for (int i = b->count; i >= 0; i--) {
        uint32_t high = b->limb[i] << rest;
        uint32_t low = rest && i > 0 ? b->limb[i - 1] >> (32 - rest) : 0;
        b->limb[i + words] = high | low;
    }
    for (int i = 0; i < words; i++) b->limb[i] = 0;
    b->count += words + 1;
    while (b->count > 0 && b->limb[b->count - 1] == 0) b->count--;
}

static void big_pow10(struct big *b, int n) {
    for (; n >= 9; n -= 9) big_mul_add(b, 1000000000u, 0);
    uint32_t p = 1;
    while (n-- > 0) p *= 10;
    if (p > 1) big_mul_add(b, p, 0);
}

static int big_compare(const struct big *a, const struct big *b) {
    if (a->count != b->count) return a->count < b->count ? -1 : 1;
    for (int i = a->count - 1; i >= 0; i--) {
        if (a->limb[i] != b->limb[i]) return a->limb[i] < b->limb[i] ? -1 : 1;
    }
    return 0;
}

/* A positive double (or the bits of +inf, as 2^1024) as m * 2^k. */
static void split(uint64_t bits, uint64_t *m, int *k) {
    int biased = (int)(bits >> 52);
    *m = bits & ((1ull << 52) - 1);
    if (biased) *m |= 1ull << 52;
    else biased = 1;
    *k = biased - 1075;
}

/* Compare digits * 10^e with the point halfway between the doubles with
   bits a and b (adjacent). */
static int compare_halfway(const char *digits, int count, int e, uint64_t a, uint64_t b) {
    uint64_t ma, mb;
    int ka, kb;
    split(a, &ma, &ka);
    split(b, &mb, &kb);
    int kmin = ka < kb ? ka : kb;
    /* halfway * 2^(1 - kmin) = ma * 2^(ka - kmin) + mb * 2^(kb - kmin) */
    struct big left, right, part;               /* 3 KiB of stack */
    big_set(&right, ma);
    big_shift(&right, ka - kmin);
    big_set(&part, mb);
    big_shift(&part, kb - kmin);
    uint64_t carry = 0;                         /* right += part */
    int n = right.count > part.count ? right.count : part.count;
    for (int i = 0; i < n; i++) {
        uint64_t v = (uint64_t)(i < right.count ? right.limb[i] : 0) + (i < part.count ? part.limb[i] : 0) + carry;
        right.limb[i] = (uint32_t)v;
        carry = v >> 32;
    }
    right.count = n;
    if (carry) right.limb[right.count++] = (uint32_t)carry;
    left.count = 0;
    for (int i = 0; i < count; i++) {
        if (left.count == 0) big_set(&left, (uint64_t)(digits[i] - '0'));
        else big_mul_add(&left, 10, (uint32_t)(digits[i] - '0'));
    }
    /* Move the negative powers to the other side. */
    if (e >= 0) big_pow10(&left, e);
    else big_pow10(&right, -e);
    if (1 - kmin >= 0) big_shift(&left, 1 - kmin);
    else big_shift(&right, kmin - 1);
    return big_compare(&left, &right);
}

static long double scale2(long double x, int e) {
    long double r;
    double ed = e;
    long double el = ed;
    __asm__ ("fscale" : "=t"(r) : "0"(x), "u"(el));
    return r;
}

static long double pow10l(int n) {
    long double result = 1, base = 10;
    unsigned u = n < 0 ? -n : n;
    for (; u; u >>= 1, base *= base) if (u & 1) result *= base;
    return n < 0 ? 1 / result : result;
}

static bool match(const char **s, const char *word) {
    size_t i = 0;
    for (; word[i]; i++) if (tolower((unsigned char)(*s)[i]) != word[i]) return false;
    *s += i;
    return true;
}

static double parse_hex(const char *s, const char **end) {
    uint64_t mantissa = 0;
    int exponent = 0;
    bool any = false, point = false;
    for (;; s++) {
        int d;
        if (*s == '.' && !point) {
            point = true;
            continue;
        }
        if (isdigit((unsigned char)*s)) d = *s - '0';
        else if (isxdigit((unsigned char)*s)) d = (*s | 32) - 'a' + 10;
        else break;
        any = true;
        if (mantissa >> 60) {                   /* full: what is left only rounds */
            if (d) mantissa |= 1;
            if (!point) exponent += 4;
        } else {
            mantissa = mantissa * 16 + (uint64_t)d;
            if (point) exponent -= 4;
        }
    }
    if (!any) return *end = NULL, 0;
    if ((*s | 32) == 'p') {
        const char *p = s + 1;
        bool negative = *p == '-';
        if (*p == '+' || *p == '-') p++;
        if (isdigit((unsigned char)*p)) {
            long e = 0;
            while (isdigit((unsigned char)*p)) {
                if (e < 100000) e = e * 10 + (*p - '0');
                p++;
            }
            exponent += negative ? -(int)e : (int)e;
            s = p;
        }
    }
    *end = s;
    if (mantissa == 0) return 0;
    /* The long double is exact, so turning it into a double rounds once
       (except deep in the subnormals, where it may round twice). */
    double result = (double)scale2((long double)mantissa, exponent);
    if (result == 0 || __builtin_isinf(result)) errno = ERANGE;
    return result;
}

double strtod(const char *text, char **end) {
    const char *s = text;
    while (isspace((unsigned char)*s)) s++;
    bool negative = *s == '-';
    if (*s == '+' || *s == '-') s++;
    double result;
    const char *after = s;
    if (match(&after, "infinity") || match(&after, "inf")) {
        result = __builtin_inf();
    } else if (match(&after, "nan")) {
        if (*after == '(') {
            const char *p = after + 1;
            while (isalnum((unsigned char)*p) || *p == '_') p++;
            if (*p == ')') after = p + 1;
        }
        result = __builtin_nan("");
    } else if (s[0] == '0' && (s[1] | 32) == 'x' &&
               (isxdigit((unsigned char)s[2]) || (s[2] == '.' && isxdigit((unsigned char)s[3])))) {
        result = parse_hex(s + 2, &after);
    } else {
        /* The significant digits, without leading zeros, and the exponent. */
        char digits[KEEP_DIGITS + 1];
        int count = 0, exponent = 0;
        bool any = false, point = false, more = false;
        for (;; s++) {
            if (*s == '.' && !point) {
                point = true;
                continue;
            }
            if (!isdigit((unsigned char)*s)) break;
            any = true;
            if (*s == '0' && count == 0) {
                if (point) exponent--;
                continue;
            }
            if (count < KEEP_DIGITS) {
                digits[count++] = *s;
                if (point) exponent--;
            } else {
                if (*s != '0') more = true;
                if (!point) exponent++;
            }
        }
        if (!any) {
            if (end) *end = (char *)text;
            return 0;
        }
        if ((*s | 32) == 'e') {
            const char *p = s + 1;
            bool minus = *p == '-';
            if (*p == '+' || *p == '-') p++;
            if (isdigit((unsigned char)*p)) {
                long e = 0;
                while (isdigit((unsigned char)*p)) {
                    if (e < 100000) e = e * 10 + (*p - '0');
                    p++;
                }
                exponent += minus ? -(int)e : (int)e;
                s = p;
            }
        }
        after = s;
        if (more) {                             /* a nonzero digit was cut off */
            digits[count++] = '1';
            exponent--;
        }
        while (count > 0 && digits[count - 1] == '0') count--, exponent++;
        if (count == 0) {
            result = 0;
        } else if (exponent + count > 310) {
            result = __builtin_inf();
            errno = ERANGE;
        } else if (exponent + count < -330) {
            result = 0;
            errno = ERANGE;
        } else if (count <= 15 && exponent >= -22 && exponent <= 22) {
            /* Exact digits and an exact power of ten: one rounding. */
            uint64_t m = 0;
            for (int i = 0; i < count; i++) m = m * 10 + (uint64_t)(digits[i] - '0');
            static const double powers[] = { 1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10,
                1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22 };
            result = exponent >= 0 ? (double)m * powers[exponent] : (double)m / powers[-exponent];
        } else {
            uint64_t m = 0;
            int used = count < 19 ? count : 19;
            for (int i = 0; i < used; i++) m = m * 10 + (uint64_t)(digits[i] - '0');
            double guess = (double)((long double)m * pow10l(exponent + count - used));
            uint64_t bits;
            memcpy(&bits, &guess, sizeof(bits));
            const uint64_t inf = 0x7FF0000000000000ull;
            if (bits > inf) bits = inf;
            for (int step = 0; step < 64; step++) {
                if (bits < inf) {
                    int c = compare_halfway(digits, count, exponent, bits, bits + 1);
                    if (c > 0 || (c == 0 && (bits & 1))) {
                        bits++;
                        continue;
                    }
                }
                if (bits > 0) {
                    int c = compare_halfway(digits, count, exponent, bits - 1, bits);
                    if (c < 0 || (c == 0 && (bits & 1))) {
                        bits--;
                        continue;
                    }
                }
                break;
            }
            memcpy(&result, &bits, sizeof(result));
            if (bits == inf || bits == 0) errno = ERANGE;
        }
    }
    if (after == NULL) {                        /* "0x" with no digits: just the 0 */
        after = s + 1;
        result = 0;
    }
    if (end) *end = (char *)after;
    return negative ? -result : result;
}

float strtof(const char *s, char **end) { return (float)strtod(s, end); }
long double strtold(const char *s, char **end) { return strtod(s, end); }
