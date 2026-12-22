/* printf and friends. Everything is formatted by one function that hands
   its output to a sink: a buffer (snprintf), a growing buffer (asprintf),
   a file descriptor (dprintf) or a stream (fprintf). A descriptor or a
   stream gets it in chunks of 256 bytes, so one printf to an unbuffered
   stdout is usually one system call.

   Floating point is exact: a double is an integer times a power of two,
   so its decimal digits are found with big-number arithmetic (at most
   about 770 of them) and then rounded once, to nearest (ties to even). */
#include "libc.h"
#include "stdio_impl.h"

enum sink_kind { TO_BUFFER, TO_HEAP, TO_FD, TO_STREAM };

struct sink {
    enum sink_kind kind;
    char *buffer;                   /* TO_BUFFER: the caller's; TO_HEAP: ours */
    size_t size, used;              /* its size, and characters so far        */
    int fd;                         /* TO_FD */
    FILE *stream;                   /* TO_STREAM */
    bool failed;                    /* a write or an allocation failed */
    char chunk[256];
    size_t in_chunk;
};

static void flush(struct sink *s) {
    if (s->in_chunk == 0) return;
    if (s->kind == TO_FD) {
        const char *p = s->chunk;
        size_t left = s->in_chunk;
        while (left > 0) {
            ssize_t n = write(s->fd, p, left);
            if (n <= 0) {
                s->failed = true;
                break;
            }
            p += n;
            left -= n;
        }
    } else if (__stdio_write(s->stream, s->chunk, s->in_chunk) != s->in_chunk) {
        s->failed = true;
    }
    s->in_chunk = 0;
}

static void put(struct sink *s, char c) {
    if (s->kind == TO_FD || s->kind == TO_STREAM) {
        if (s->in_chunk == sizeof(s->chunk)) flush(s);
        s->chunk[s->in_chunk++] = c;
    } else if (s->kind == TO_HEAP) {
        if (s->used + 1 >= s->size && !s->failed) {
            size_t size = s->size ? s->size * 2 : 64;
            char *bigger = realloc(s->buffer, size);
            if (bigger == NULL) s->failed = true;
            else s->buffer = bigger, s->size = size;
        }
        if (!s->failed) s->buffer[s->used] = c;
    } else if (s->used + 1 < s->size) {
        s->buffer[s->used] = c;
    }
    s->used++;                      /* counts all of it, as C asks */
}

static void put_many(struct sink *s, char c, int count) {
    while (count-- > 0) put(s, c);
}

static void put_text(struct sink *s, const char *text, size_t length) {
    for (size_t i = 0; i < length; i++) put(s, text[i]);
}

/* ---- Exact decimal digits of a double ---- */

#define MAX_DIGITS 800              /* 2^-1074 * (2^53 - 1) has 767 */
#define LIMBS      ((MAX_DIGITS + 8) / 9 + 2)

struct decimal {
    char digits[MAX_DIGITS + 2];    /* no leading zero (except for 0 itself) */
    int length;
    int point;                      /* value = 0.digits * 10^point */
};

/* limbs (base 10^9, least significant first) *= factor; factor < 2^32. */
static int multiply(uint32_t *limbs, int count, uint32_t factor) {
    uint64_t carry = 0;
    for (int i = 0; i < count; i++) {
        uint64_t v = (uint64_t)limbs[i] * factor + carry;
        limbs[i] = (uint32_t)(v % 1000000000u);
        carry = v / 1000000000u;
    }
    while (carry) {
        limbs[count++] = (uint32_t)(carry % 1000000000u);
        carry /= 1000000000u;
    }
    return count;
}

/* x is finite and not negative. */
static void to_decimal(double x, struct decimal *d) {
    uint64_t bits;
    memcpy(&bits, &x, sizeof(bits));
    int biased = (int)(bits >> 52) & 0x7FF;
    uint64_t mantissa = bits & ((1ull << 52) - 1);
    if (biased) mantissa |= 1ull << 52;
    else biased = 1;                            /* subnormal */
    int exponent = biased - 1075;               /* x = mantissa * 2^exponent */
    if (mantissa == 0) {
        d->digits[0] = '0';
        d->length = 1;
        d->point = 1;
        return;
    }
    uint32_t limbs[LIMBS];
    int count = 0;
    for (uint64_t m = mantissa; m; m /= 1000000000u) limbs[count++] = (uint32_t)(m % 1000000000u);
    int shift = 0;                              /* the digits are value * 10^shift */
    for (; exponent >= 29; exponent -= 29) count = multiply(limbs, count, 1u << 29);
    if (exponent > 0) count = multiply(limbs, count, 1u << exponent);
    /* m * 2^-k = m * 5^k / 10^k */
    for (; exponent <= -13; exponent += 13, shift += 13) count = multiply(limbs, count, 1220703125u);
    if (exponent < 0) {
        uint32_t five = 1;
        for (int i = exponent; i < 0; i++) five *= 5;
        count = multiply(limbs, count, five);
        shift += -exponent;
    }
    /* Most significant limb without its leading zeros, the rest as 9 digits. */
    char *out = d->digits;
    int n = 0;
    char top[10];
    int t = 0;
    for (uint32_t v = limbs[count - 1]; v; v /= 10) top[t++] = (char)('0' + v % 10);
    while (t > 0) out[n++] = top[--t];
    for (int i = count - 2; i >= 0; i--) {
        uint32_t v = limbs[i];
        for (int k = 8; k >= 0; k--) {
            out[n + k] = (char)('0' + v % 10);
            v /= 10;
        }
        n += 9;
    }
    while (n > 1 && out[n - 1] == '0') n--, shift--;    /* trailing zeros say nothing */
    d->length = n;
    d->point = n - shift;
}

/* Keep `keep` digits (it may be 0 or less), rounding to nearest, ties to
   even. Afterwards length <= max(keep, 1). */
static void round_decimal(struct decimal *d, int keep) {
    if (keep >= d->length) return;
    if (keep < 0) {                             /* far below half a unit: 0 */
        d->digits[0] = '0';
        d->length = 1;
        d->point = 1;
        return;
    }
    char next = d->digits[keep];
    bool up = next > '5';
    if (next == '5') {
        bool more = false;
        for (int i = keep + 1; i < d->length; i++) if (d->digits[i] != '0') more = true;
        up = more || (keep > 0 && (d->digits[keep - 1] - '0') % 2 == 1);
    }
    d->length = keep;
    if (up) {
        int i = keep - 1;
        while (i >= 0 && d->digits[i] == '9') d->digits[i--] = '0';
        if (i >= 0) {
            d->digits[i]++;
        } else {                                /* 999 became 1000 */
            d->digits[0] = '1';
            for (int k = 1; k < keep; k++) d->digits[k] = '0';
            if (keep == 0) d->length = 1;
            d->point++;
        }
    }
    if (d->length == 0) {                       /* rounded down to nothing */
        d->digits[0] = '0';
        d->length = 1;
        d->point = 1;
    }
}

static char digit_at(const struct decimal *d, int i) {
    return i >= 0 && i < d->length ? d->digits[i] : '0';
}

struct spec {
    bool left, plus, space, zero, alternate;
    int width, precision;
};

/* Pad, sign, the body from emit(), and pad again: total is the body's length. */
static void pad_before(struct sink *s, const struct spec *f, char sign, int body, bool zeros) {
    int total = body + (sign != 0);
    if (!f->left && !(f->zero && zeros)) put_many(s, ' ', f->width - total);
    if (sign) put(s, sign);
    if (!f->left && f->zero && zeros) put_many(s, '0', f->width - total);
}

static void pad_after(struct sink *s, const struct spec *f, char sign, int body) {
    if (f->left) put_many(s, ' ', f->width - body - (sign != 0));
}

static void format_hex_float(struct sink *s, const struct spec *f, double x, char sign, bool upper) {
    uint64_t bits;
    memcpy(&bits, &x, sizeof(bits));
    int biased = (int)(bits >> 52) & 0x7FF;
    uint64_t mantissa = bits & ((1ull << 52) - 1);
    int exponent = biased ? biased - 1023 : (mantissa ? -1022 : 0);
    int lead = biased ? 1 : 0;
    int digits = 13;                            /* hex digits after the point */
    if (f->precision >= 0 && f->precision < 13) {
        int drop = (13 - f->precision) * 4;
        uint64_t half = 1ull << (drop - 1), rest = mantissa & ((1ull << drop) - 1);
        mantissa >>= drop;
        if (rest > half || (rest == half && (mantissa & 1))) mantissa++;
        if (mantissa >> (f->precision * 4)) {   /* carried into the leading digit */
            lead++;
            mantissa &= (1ull << (f->precision * 4)) - 1;
        }
        digits = f->precision;
    } else if (f->precision < 0) {
        while (digits > 0 && (mantissa & 15) == 0) mantissa >>= 4, digits--;
    }
    const char *set = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char body[64];
    int n = 0;
    body[n++] = '0';
    body[n++] = upper ? 'X' : 'x';
    body[n++] = set[lead];
    int precision = f->precision > 13 ? f->precision : digits;
    if (precision > 0 || f->alternate) body[n++] = '.';
    for (int i = digits - 1; i >= 0; i--) body[n++] = set[(mantissa >> (i * 4)) & 15];
    int extra = precision - digits;             /* %.20a: zeros past 13 digits */
    char tail[16];
    int t = 0;
    tail[t++] = upper ? 'P' : 'p';
    tail[t++] = exponent < 0 ? '-' : '+';
    char e[8];
    int en = 0;
    unsigned ue = exponent < 0 ? -exponent : exponent;
    do e[en++] = (char)('0' + ue % 10); while (ue /= 10);
    while (en > 0) tail[t++] = e[--en];
    int body_length = n + extra + t;
    /* The zeros of the 0 flag go after "0x". */
    if (!f->left && f->zero) {
        if (sign) put(s, sign);
        put_text(s, body, 2);
        put_many(s, '0', f->width - body_length - (sign != 0));
        put_text(s, body + 2, n - 2);
    } else {
        pad_before(s, f, sign, body_length, false);
        put_text(s, body, n);
    }
    put_many(s, '0', extra);
    put_text(s, tail, t);
    pad_after(s, f, sign, body_length);
}

static void format_float(struct sink *s, const struct spec *f, char conversion, double x) {
    bool upper = conversion >= 'A' && conversion <= 'Z';
    char lower = (char)(conversion | 32);
    char sign = __builtin_signbit(x) ? '-' : f->plus ? '+' : f->space ? ' ' : 0;
    if (__builtin_isnan(x) || __builtin_isinf(x)) {
        const char *text = __builtin_isnan(x) ? (upper ? "NAN" : "nan") : (upper ? "INF" : "inf");
        pad_before(s, f, sign, 3, false);
        put_text(s, text, 3);
        pad_after(s, f, sign, 3);
        return;
    }
    x = __builtin_fabs(x);
    if (lower == 'a') {
        format_hex_float(s, f, x, sign, upper);
        return;
    }
    int precision = f->precision < 0 ? 6 : f->precision;
    struct decimal d;
    to_decimal(x, &d);

    char style = lower;
    bool trim = false;
    if (lower == 'g') {
        int p = precision == 0 ? 1 : precision;
        round_decimal(&d, p);
        int exponent = x == 0 ? 0 : d.point - 1;
        if (exponent < p && exponent >= -4) {
            style = 'f';
            precision = p - 1 - exponent;
        } else {
            style = 'e';
            precision = p - 1;
        }
        trim = !f->alternate;
    }
    if (style == 'f') {
        round_decimal(&d, x == 0 ? 1 : d.point + precision);
        if (trim) {
            while (precision > 0 && digit_at(&d, d.point + precision - 1) == '0') precision--;
        }
        bool value_zero = d.length == 1 && d.digits[0] == '0';
        int whole = value_zero || d.point <= 0 ? 1 : d.point;
        bool dot = precision > 0 || f->alternate;
        int body = whole + dot + precision;
        pad_before(s, f, sign, body, true);
        if (value_zero || d.point <= 0) put(s, '0');
        else for (int i = 0; i < d.point; i++) put(s, digit_at(&d, i));
        if (dot) put(s, '.');
        int first = value_zero ? d.length + 1 : d.point;    /* 0: every digit is '0' */
        for (int i = 0; i < precision; i++) put(s, value_zero ? '0' : digit_at(&d, first + i));
        pad_after(s, f, sign, body);
        return;
    }
    /* 'e' */
    round_decimal(&d, precision + 1);
    if (trim) {
        while (precision > 0 && digit_at(&d, precision) == '0') precision--;
    }
    int exponent = x == 0 ? 0 : d.point - 1;
    char e[8];
    int en = 0;
    unsigned ue = exponent < 0 ? -exponent : exponent;
    do e[en++] = (char)('0' + ue % 10); while (ue /= 10);
    if (en < 2) e[en++] = '0';
    bool dot = precision > 0 || f->alternate;
    int body = 1 + dot + precision + 2 + en;
    pad_before(s, f, sign, body, true);
    put(s, digit_at(&d, 0));
    if (dot) put(s, '.');
    for (int i = 1; i <= precision; i++) put(s, digit_at(&d, i));
    put(s, upper ? 'E' : 'e');
    put(s, exponent < 0 ? '-' : '+');
    while (en > 0) put(s, e[--en]);
    pad_after(s, f, sign, body);
}

/* ---- The format string ---- */

static void format(struct sink *s, const char *fmt, va_list args) {
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            put(s, *fmt);
            continue;
        }
        fmt++;
        struct spec f = { false, false, false, false, false, 0, -1 };
        for (;; fmt++) {
            if (*fmt == '-') f.left = true;
            else if (*fmt == '+') f.plus = true;
            else if (*fmt == ' ') f.space = true;
            else if (*fmt == '0') f.zero = true;
            else if (*fmt == '#') f.alternate = true;
            else break;
        }
        if (*fmt == '*') {
            f.width = va_arg(args, int);
            if (f.width < 0) f.left = true, f.width = -f.width;
            fmt++;
        } else {
            while (isdigit(*fmt)) f.width = f.width * 10 + (*fmt++ - '0');
        }
        if (*fmt == '.') {
            fmt++;
            f.precision = 0;
            if (*fmt == '*') {
                f.precision = va_arg(args, int);    /* negative: as if none */
                fmt++;
            } else {
                while (isdigit(*fmt)) f.precision = f.precision * 10 + (*fmt++ - '0');
            }
        }
        int size = 0;                       /* -2 hh, -1 h, 0 int, 1 long, 2 long double */
        if (*fmt == 'h') size = fmt[1] == 'h' ? (fmt++, -2) : -1, fmt++;
        else if (*fmt == 'l') size = 1, fmt += fmt[1] == 'l' ? 2 : 1;
        else if (*fmt == 'z' || *fmt == 'j' || *fmt == 't') size = 1, fmt++;
        else if (*fmt == 'L') size = 2, fmt++;

        char digits[24];
        const char *text = digits;
        int length = 0;
        char sign = 0;
        const char *prefix = "";
        switch (*fmt) {
        case 'd': case 'i': {
            int64_t v = size == 1 ? va_arg(args, long) : va_arg(args, int);
            if (size == -1) v = (short)v;
            if (size == -2) v = (signed char)v;
            uint64_t u = v < 0 ? -(uint64_t)v : (uint64_t)v;
            sign = v < 0 ? '-' : f.plus ? '+' : f.space ? ' ' : 0;
            if (u || f.precision != 0) {
                do digits[sizeof(digits) - ++length] = (char)('0' + u % 10); while (u /= 10);
            }
            text = digits + sizeof(digits) - length;
            break;
        }
        case 'u': case 'x': case 'X': case 'o': case 'p': {
            uint64_t u = *fmt == 'p' ? (uint64_t)va_arg(args, void *)
                       : size == 1 ? va_arg(args, unsigned long) : va_arg(args, unsigned);
            if (size == -1) u = (unsigned short)u;
            if (size == -2) u = (unsigned char)u;
            unsigned base = *fmt == 'o' ? 8 : *fmt == 'u' ? 10 : 16;
            const char *set = *fmt == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            if (*fmt == 'p') prefix = "0x";
            else if (f.alternate && u && base == 16) prefix = *fmt == 'X' ? "0X" : "0x";
            if (u || f.precision != 0 || *fmt == 'p') {
                do digits[sizeof(digits) - ++length] = set[u % base]; while (u /= base);
            }
            if (f.alternate && base == 8 && (length == 0 || digits[sizeof(digits) - length] != '0')) {
                digits[sizeof(digits) - ++length] = '0';
            }
            text = digits + sizeof(digits) - length;
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            double v = size == 2 ? (double)va_arg(args, long double) : va_arg(args, double);
            format_float(s, &f, *fmt, v);
            continue;
        }
        case 'n': {
            void *p = va_arg(args, void *);
            if (size == 1) *(long *)p = (long)s->used;
            else if (size == -1) *(short *)p = (short)s->used;
            else if (size == -2) *(signed char *)p = (signed char)s->used;
            else *(int *)p = (int)s->used;
            continue;
        }
        case 'c':
            digits[0] = (char)va_arg(args, int);
            length = 1;
            f.precision = -1;
            break;
        case 's':
            text = va_arg(args, const char *);
            if (text == NULL) text = "(null)";
            length = f.precision >= 0 ? (int)strnlen(text, f.precision) : (int)strlen(text);
            f.precision = -1;
            break;
        case '%':
            put(s, '%');
            continue;
        case '\0':
            return;
        default:                            /* unknown: print it as it is */
            put(s, '%');
            put(s, *fmt);
            continue;
        }
        /* A number's precision is its least number of digits. */
        int zeros = f.precision > length ? f.precision - length : 0;
        if (f.precision >= 0) f.zero = false;
        int total = length + zeros + (sign != 0) + (int)strlen(prefix);
        if (!f.left && !f.zero) put_many(s, ' ', f.width - total);
        if (sign) put(s, sign);
        put_text(s, prefix, strlen(prefix));
        if (!f.left && f.zero) put_many(s, '0', f.width - total);
        put_many(s, '0', zeros);
        put_text(s, text, length);
        if (f.left) put_many(s, ' ', f.width - total);
    }
}

/* ---- The entry points ---- */

static int result(struct sink *s) {
    if (s->failed) return -1;
    return s->used > INT32_MAX ? -1 : (int)s->used;
}

int vsnprintf(char *out, size_t size, const char *fmt, va_list args) {
    struct sink s = { .kind = TO_BUFFER, .buffer = out, .size = size };
    format(&s, fmt, args);
    if (size) out[s.used < size ? s.used : size - 1] = '\0';
    return result(&s);
}

int vsprintf(char *out, const char *fmt, va_list args) {
    return vsnprintf(out, (size_t)-1 / 2, fmt, args);
}

int vasprintf(char **out, const char *fmt, va_list args) {
    struct sink s = { .kind = TO_HEAP };
    format(&s, fmt, args);
    put(&s, '\0');
    if (s.failed) {
        free(s.buffer);
        *out = NULL;
        return -1;
    }
    *out = s.buffer;
    return (int)s.used - 1;
}

int vdprintf(int fd, const char *fmt, va_list args) {
    struct sink s = { .kind = TO_FD, .fd = fd };
    format(&s, fmt, args);
    flush(&s);
    return result(&s);
}

int vfprintf(FILE *stream, const char *fmt, va_list args) {
    struct sink s = { .kind = TO_STREAM, .stream = stream };
    __stdio_lock(stream);
    format(&s, fmt, args);
    flush(&s);
    __stdio_unlock(stream);
    return result(&s);
}

int vprintf(const char *fmt, va_list args) {
    return vfprintf(stdout, fmt, args);
}

#define VARIADIC(call) \
    va_list args;      \
    va_start(args, fmt); \
    int n = call;      \
    va_end(args);      \
    return n

int snprintf(char *out, size_t size, const char *fmt, ...) { VARIADIC(vsnprintf(out, size, fmt, args)); }
int sprintf(char *out, const char *fmt, ...) { VARIADIC(vsprintf(out, fmt, args)); }
int asprintf(char **out, const char *fmt, ...) { VARIADIC(vasprintf(out, fmt, args)); }
int dprintf(int fd, const char *fmt, ...) { VARIADIC(vdprintf(fd, fmt, args)); }
int fprintf(FILE *stream, const char *fmt, ...) { VARIADIC(vfprintf(stream, fmt, args)); }
int printf(const char *fmt, ...) { VARIADIC(vfprintf(stdout, fmt, args)); }
