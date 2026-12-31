/* Mathematics (math.h). Rounding, square roots and the like use SSE;
   logarithms, powers and trigonometry use the x87's own instructions on
   80-bit long doubles (64-bit mantissas), so the double result is
   usually correctly rounded and always within an ulp or so. */
#include "libc.h"

typedef long double ld;

#define LN2   0.693147180559945309417232121458176568L
#define LOG2E 1.442695040888963407359924681001892137L
#define LG2   0.301029995663981195213738894724493027L   /* log10(2) */
#define PI    3.141592653589793238462643383279502884L

/* ---- x87 helpers ---- */

static ld x_yl2x(ld y, ld x) {          /* y * log2(x) */
    ld r;
    __asm__ ("fyl2x" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
    return r;
}

static ld x_yl2xp1(ld y, ld x) {        /* y * log2(1 + x), |x| < 0.29 */
    ld r;
    __asm__ ("fyl2xp1" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
    return r;
}

static ld x_2xm1(ld x) {                /* 2^x - 1, |x| <= 1 */
    ld r;
    __asm__ ("f2xm1" : "=t"(r) : "0"(x));
    return r;
}

static ld x_scale(ld x, ld n) {         /* x * 2^trunc(n) */
    ld r;
    __asm__ ("fscale" : "=t"(r) : "0"(x), "u"(n));
    return r;
}

static ld x_rndint(ld x) {
    ld r;
    __asm__ ("frndint" : "=t"(r) : "0"(x));
    return r;
}

static ld x_prem(ld x, ld y, bool ieee) {   /* x - y*n, n rounded (fprem1) or cut (fprem) */
    ld r;
    if (ieee) {
        __asm__ ("1: fprem1\n fnstsw %%ax\n testw $0x400, %%ax\n jnz 1b"
                 : "=t"(r) : "0"(x), "u"(y) : "ax", "cc");
    } else {
        __asm__ ("1: fprem\n fnstsw %%ax\n testw $0x400, %%ax\n jnz 1b"
                 : "=t"(r) : "0"(x), "u"(y) : "ax", "cc");
    }
    return r;
}

static ld x_sqrt(ld x) {
    ld r;
    __asm__ ("fsqrt" : "=t"(r) : "0"(x));
    return r;
}

static ld x_atan2(ld y, ld x) {
    ld r;
    __asm__ ("fpatan" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
    return r;
}

/* fsin, fcos and fptan want |x| < 2^63: bring bigger ones into range. */
static ld reduce(ld x) {
    if (__builtin_fabsl(x) < 0x1p62L) return x;
    return x_prem(x, 2 * PI, true);
}

/* 2^x for any x, in long double. */
static ld exp2l_(ld x) {
    if (x > 16500) return __builtin_infl();
    if (x < -16500) return 0;
    ld n = x_rndint(x);
    return x_scale(x_2xm1(x - n) + 1, n);
}

/* ---- Bits ---- */

static uint64_t bits_of(double x) {
    uint64_t b;
    memcpy(&b, &x, sizeof(b));
    return b;
}

static double from_bits(uint64_t b) {
    double x;
    memcpy(&x, &b, sizeof(x));
    return x;
}

double fabs(double x) { return __builtin_fabs(x); }
double copysign(double x, double y) { return __builtin_copysign(x, y); }

double sqrt(double x) {
    double r;
    __asm__ ("sqrtsd %1, %0" : "=x"(r) : "x"(x));
    return r;
}

/* Values this big are whole already (or inf, or nan). */
#define WHOLE 0x1p52

double trunc(double x) {
    if (!(__builtin_fabs(x) < WHOLE)) return x;
    return __builtin_copysign((double)(long long)x, x);
}

double floor(double x) {
    if (!(__builtin_fabs(x) < WHOLE)) return x;
    double t = (double)(long long)x;
    if (t > x) t -= 1;
    return __builtin_copysign(t, x);
}

double ceil(double x) {
    if (!(__builtin_fabs(x) < WHOLE)) return x;
    double t = (double)(long long)x;
    if (t < x) t += 1;
    return __builtin_copysign(t, x);
}

double round(double x) {                /* halfway: away from zero */
    if (!(__builtin_fabs(x) < WHOLE)) return x;
    double t = trunc(x);
    if (__builtin_fabs(x - t) >= 0.5) t += x < 0 ? -1 : 1;
    return __builtin_copysign(t, x);
}

double rint(double x) {                 /* in the current rounding mode */
    if (!(__builtin_fabs(x) < WHOLE)) return x;
    long long n;
    __asm__ ("cvtsd2si %1, %0" : "=r"(n) : "x"(x));
    return __builtin_copysign((double)n, x);
}

double nearbyint(double x) { return rint(x); }
long lrint(double x) { return (long)rint(x); }
long lround(double x) { return (long)round(x); }

double fmod(double x, double y) {
    if (__builtin_isnan(x) || __builtin_isnan(y) || __builtin_isinf(x) || y == 0) return __builtin_nan("");
    if (__builtin_isinf(y)) return x;
    return (double)x_prem(x, y, false);  /* exact */
}

double remainder(double x, double y) {
    if (__builtin_isnan(x) || __builtin_isnan(y) || __builtin_isinf(x) || y == 0) return __builtin_nan("");
    if (__builtin_isinf(y)) return x;
    return (double)x_prem(x, y, true);
}

double modf(double x, double *whole) {
    double t = trunc(x);
    *whole = t;
    if (__builtin_isinf(x)) return __builtin_copysign(0.0, x);
    return __builtin_copysign(x - t, x);
}

double frexp(double x, int *exponent) {
    uint64_t b = bits_of(x);
    int e = (int)(b >> 52) & 0x7FF;
    if (e == 0) {
        if (x == 0) {
            *exponent = 0;
            return x;
        }
        x *= 0x1p64;                    /* subnormal: make it normal first */
        b = bits_of(x);
        e = (int)(b >> 52 & 0x7FF) - 64;
    } else if (e == 0x7FF) {
        *exponent = 0;
        return x;
    }
    *exponent = e - 1022;
    return from_bits((b & ~(0x7FFull << 52)) | (1022ull << 52));
}

/* x * 2^n with one rounding (as musl's scalbn). */
double scalbn(double x, int n) {
    double y = x;
    if (n > 1023) {
        y *= 0x1p1023;
        n -= 1023;
        if (n > 1023) {
            y *= 0x1p1023;
            n -= 1023;
            if (n > 1023) n = 1023;
        }
    } else if (n < -1022) {
        /* Down in two steps, keeping 53 bits until the last. */
        y *= 0x1p-1022 * 0x1p53;
        n += 1022 - 53;
        if (n < -1022) {
            y *= 0x1p-1022 * 0x1p53;
            n += 1022 - 53;
            if (n < -1022) n = -1022;
        }
    }
    return y * from_bits((uint64_t)(0x3FF + n) << 52);
}

double ldexp(double x, int n) { return scalbn(x, n); }

int ilogb(double x) {
    if (x == 0) return -2147483647 - 1;
    if (__builtin_isnan(x)) return -2147483647 - 1;
    if (__builtin_isinf(x)) return 2147483647;
    int e;
    frexp(x, &e);
    return e - 1;
}

double logb(double x) {
    if (x == 0) return -__builtin_inf();
    if (__builtin_isinf(x)) return __builtin_inf();
    if (__builtin_isnan(x)) return x;
    return ilogb(x);
}

double fmin(double a, double b) { return __builtin_isnan(a) ? b : __builtin_isnan(b) ? a : a < b ? a : b; }
double fmax(double a, double b) { return __builtin_isnan(a) ? b : __builtin_isnan(b) ? a : a > b ? a : b; }
double fdim(double a, double b) { return __builtin_isnan(a) || __builtin_isnan(b) ? a + b : a > b ? a - b : 0; }

/* Not fused: a*b is kept in 64 bits of mantissa, which is exact when the
   factors have at most 32 significant bits each. */
double fma(double a, double b, double c) { return (double)((ld)a * b + c); }

double hypot(double x, double y) {
    if (__builtin_isinf(x) || __builtin_isinf(y)) return __builtin_inf();
    return (double)x_sqrt((ld)x * x + (ld)y * y);
}

/* ---- Exponentials and logarithms ---- */

double exp2(double x) {
    if (__builtin_isnan(x)) return x;
    return (double)exp2l_(x);
}

double exp(double x) {
    if (__builtin_isnan(x)) return x;
    return (double)exp2l_((ld)x * LOG2E);
}

double expm1(double x) {
    if (__builtin_isnan(x)) return x;
    ld t = (ld)x * LOG2E;
    if (__builtin_fabsl(t) <= 1) return (double)x_2xm1(t);   /* keeps the digits of a tiny x */
    return (double)(exp2l_(t) - 1);
}

static double log_base(double x, ld factor) {
    if (__builtin_isnan(x)) return x;
    if (x < 0) return __builtin_nan("");
    if (x == 0) return -__builtin_inf();
    if (__builtin_isinf(x)) return x;
    return (double)x_yl2x(factor, x);
}

double log(double x) { return log_base(x, LN2); }
double log2(double x) { return log_base(x, 1); }
double log10(double x) { return log_base(x, LG2); }

double log1p(double x) {
    if (__builtin_isnan(x)) return x;
    if (x < -1) return __builtin_nan("");
    if (x == -1) return -__builtin_inf();
    if (__builtin_fabs(x) < 0.29) return (double)x_yl2xp1(LN2, x);
    return (double)x_yl2x(LN2, (ld)x + 1);
}

static bool is_integer(double y) { return __builtin_fabs(y) < WHOLE ? trunc(y) == y : !__builtin_isinf(y); }
static bool is_odd(double y) { return __builtin_fabs(y) < 0x1p53 && is_integer(y) && ((long long)y & 1); }

/* C99 Annex F's special cases first, then 2^(y log2 |x|). */
double pow(double x, double y) {
    if (y == 0 || x == 1) return 1;
    if (__builtin_isnan(x) || __builtin_isnan(y)) return x + y;
    if (x == 0) {
        bool odd = is_odd(y);
        if (y < 0) return odd ? __builtin_copysign(__builtin_inf(), x) : __builtin_inf();
        return odd ? x : 0;
    }
    if (__builtin_isinf(y)) {
        if (x == -1) return 1;
        bool bigger = __builtin_fabs(x) > 1;
        return (y > 0) == bigger ? __builtin_inf() : 0;
    }
    if (__builtin_isinf(x)) {
        bool negative = x < 0 && is_odd(y);
        double r = y < 0 ? 0 : __builtin_inf();
        return negative ? -r : r;
    }
    bool negative = false;
    if (x < 0) {
        if (!is_integer(y)) return __builtin_nan("");
        negative = is_odd(y);
        x = -x;
    }
    ld r;
    if (is_integer(y) && __builtin_fabs(y) <= 64) {
        /* Small whole powers by squaring: exact while it fits in 64 bits. */
        ld base = x;
        r = 1;
        for (long long n = (long long)__builtin_fabs(y); n; n >>= 1, base *= base) if (n & 1) r *= base;
        if (y < 0) r = 1 / r;
    } else {
        r = exp2l_((ld)y * x_yl2x(1, x));
    }
    return negative ? -(double)r : (double)r;
}

double cbrt(double x) {
    if (x == 0 || __builtin_isnan(x) || __builtin_isinf(x)) return x;
    ld a = __builtin_fabs(x);
    ld r = exp2l_(x_yl2x(1, a) / 3);
    r = r - (r * r * r - a) / (3 * r * r);  /* one Newton step */
    return __builtin_copysign((double)r, x);
}

/* ---- Trigonometry ---- */

double sin(double x) {
    if (__builtin_isinf(x)) return __builtin_nan("");
    ld r, a = reduce(x);
    __asm__ ("fsin" : "=t"(r) : "0"(a));
    return (double)r;
}

double cos(double x) {
    if (__builtin_isinf(x)) return __builtin_nan("");
    ld r, a = reduce(x);
    __asm__ ("fcos" : "=t"(r) : "0"(a));
    return (double)r;
}

double tan(double x) {
    if (__builtin_isinf(x)) return __builtin_nan("");
    ld r, a = reduce(x);
    __asm__ ("fptan\n fstp %%st(0)" : "=t"(r) : "0"(a));   /* fptan also pushes 1.0 */
    return (double)r;
}

double atan2(double y, double x) {
    if (__builtin_isnan(x) || __builtin_isnan(y)) return x + y;
    return (double)x_atan2(y, x);
}

double atan(double x) { return atan2(x, 1); }

double asin(double x) {
    if (!(__builtin_fabs(x) <= 1)) return __builtin_nan("");
    return (double)x_atan2(x, x_sqrt(1 - (ld)x * x));
}

double acos(double x) {
    if (!(__builtin_fabs(x) <= 1)) return __builtin_nan("");
    return (double)x_atan2(x_sqrt(1 - (ld)x * x), x);
}

double sinh(double x) {
    if (__builtin_fabs(x) < 0.5) {
        ld e = expm1(x);
        return (double)((e + e / (e + 1)) / 2);
    }
    ld e = exp2l_((ld)x * LOG2E);
    return (double)((e - 1 / e) / 2);
}

double cosh(double x) {
    ld e = exp2l_((ld)__builtin_fabs(x) * LOG2E);
    return (double)((e + 1 / e) / 2);
}

double tanh(double x) {
    if (__builtin_isnan(x)) return x;
    if (__builtin_fabs(x) > 22) return __builtin_copysign(1.0, x);
    ld e = expm1(2 * __builtin_fabs(x));     /* e^2|x| - 1 */
    ld r = e / (e + 2);
    return __builtin_copysign((double)r, x);
}

double asinh(double x) {
    ld a = __builtin_fabs(x);
    if (a < 0x1p-28) return x;
    ld r = a > 0x1p28 ? x_yl2x(LN2, a) + LN2 : x_yl2x(LN2, a + x_sqrt(a * a + 1));
    return __builtin_copysign((double)r, x);
}

double acosh(double x) {
    if (x < 1) return __builtin_nan("");
    ld a = x;
    return (double)x_yl2x(LN2, a + x_sqrt(a * a - 1));
}

double atanh(double x) {
    if (!(__builtin_fabs(x) <= 1)) return __builtin_nan("");
    if (__builtin_fabs(x) == 1) return __builtin_copysign(__builtin_inf(), x);
    return 0.5 * log1p(2 * x / (1 - x));
}

/* ---- float ---- */

float fabsf(float x) { return __builtin_fabsf(x); }
float sqrtf(float x) { return (float)sqrt(x); }
float floorf(float x) { return (float)floor(x); }
float ceilf(float x) { return (float)ceil(x); }
float fmodf(float x, float y) { return (float)fmod(x, y); }
float powf(float x, float y) { return (float)pow(x, y); }
float expf(float x) { return (float)exp(x); }
float logf(float x) { return (float)log(x); }
float sinf(float x) { return (float)sin(x); }
float cosf(float x) { return (float)cos(x); }
float tanf(float x) { return (float)tan(x); }
float atan2f(float y, float x) { return (float)atan2(y, x); }
