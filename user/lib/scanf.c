/* sscanf and fscanf: one scanner reading from a string or a stream. */
#include "libc.h"
#include "stdio_impl.h"

struct source {
    const char *text;               /* sscanf */
    FILE *stream;                   /* fscanf (its lock held) */
    size_t count;                   /* characters taken, for %n */
    int pending;                    /* one character given back, or -1 */
};

static int next(struct source *s) {
    int c;
    if (s->pending >= 0) {
        c = s->pending;
        s->pending = -1;
    } else if (s->stream) {
        c = __stdio_getc(s->stream);
    } else {
        c = *s->text ? (unsigned char)*s->text++ : EOF;
    }
    if (c != EOF) s->count++;
    return c;
}

static void back(struct source *s, int c) {
    if (c == EOF) return;
    s->pending = c;
    s->count--;
}

/* A number's text was read ahead past what strtol or strtod used: from a
   string, all of it can go back (from a stream, only one character). */
static void give_back(struct source *s, const char *unused) {
    size_t n = strlen(unused);
    if (n == 0 || s->stream) return;
    s->text -= n + (s->pending >= 0);
    s->count -= n;
    s->pending = -1;
}

static void skip_space(struct source *s) {
    int c;
    while ((c = next(s)) != EOF && isspace(c)) { }
    back(s, c);
}

static void store_int(void *p, int size, uint64_t v) {
    if (size == 1) *(long *)p = (long)v;
    else if (size == -1) *(short *)p = (short)v;
    else if (size == -2) *(signed char *)p = (signed char)v;
    else *(int *)p = (int)v;
}

/* Does `c` belong to the set of a %[...] at `set` (after the '[')? */
static bool in_set(const char *set, const char *end, int c) {
    bool invert = *set == '^';
    if (invert) set++;
    bool found = false;
    for (const char *p = set; p < end; p++) {
        if (p[1] == '-' && p + 2 < end && p != set) {
            if (c >= (unsigned char)p[0] && c <= (unsigned char)p[2]) found = true;
            p += 2;
        } else if ((unsigned char)*p == c) {
            found = true;
        }
    }
    return found != invert;
}

static int scan(struct source *s, const char *f, va_list args) {
    int assigned = 0;
    bool any_input = false;
    for (; *f; f++) {
        if (isspace((unsigned char)*f)) {
            skip_space(s);
            continue;
        }
        if (*f != '%' || f[1] == '%') {
            if (*f == '%') f++;
            int c = next(s);
            if (c != (unsigned char)*f) {
                back(s, c);
                return c == EOF && !any_input ? EOF : assigned;
            }
            any_input = true;
            continue;
        }
        f++;
        bool store = true;
        if (*f == '*') store = false, f++;
        int width = 0;
        while (isdigit((unsigned char)*f)) width = width * 10 + (*f++ - '0');
        int size = 0;
        if (*f == 'h') size = f[1] == 'h' ? (f++, -2) : -1, f++;
        else if (*f == 'l') size = 1, f += f[1] == 'l' ? 2 : 1;
        else if (*f == 'z' || *f == 'j' || *f == 't') size = 1, f++;
        else if (*f == 'L') size = 2, f++;
        char conversion = *f;
        if (conversion == '\0') break;
        if (conversion == 'n') {
            if (store) store_int(va_arg(args, void *), size, s->count);
            continue;
        }
        if (conversion != 'c' && conversion != '[') skip_space(s);
        if (width == 0) width = conversion == 'c' ? 1 : INT32_MAX;

        char text[512];
        int n = 0, c = 0;
        switch (conversion) {
        case 'c': case 's': case '[': {
            const char *set = f + 1, *set_end = NULL;
            if (conversion == '[') {
                const char *p = set;
                if (*p == '^') p++;
                if (*p == ']') p++;
                while (*p && *p != ']') p++;
                if (*p == '\0') return assigned;
                set_end = p;
                f = p;
            }
            char *out = store ? va_arg(args, char *) : NULL;
            while (n < width && (c = next(s)) != EOF) {
                if (conversion == 's' && isspace(c)) break;
                if (conversion == '[' && !in_set(set, set_end, c)) break;
                if (out) out[n] = (char)c;
                n++;
                c = 0;
            }
            if (c != 0) back(s, c);
            if (n == 0 || (conversion == 'c' && n < width)) return c == EOF && !any_input ? EOF : assigned;
            if (out && conversion != 'c') out[n] = '\0';
            break;
        }
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': {
            int base = conversion == 'o' ? 8 : conversion == 'x' || conversion == 'X' || conversion == 'p' ? 16
                     : conversion == 'i' ? 0 : 10;
            while (n < width && n < (int)sizeof(text) - 1 && (c = next(s)) != EOF) {
                bool ok = isxdigit(c) || ((c == '+' || c == '-') && n == 0) ||
                          ((c | 32) == 'x' && n >= 1 && text[n - 1] == '0' && (base == 16 || base == 0));
                if (!ok) break;
                text[n++] = (char)c;
                c = 0;
            }
            if (c != 0) back(s, c);
            text[n] = '\0';
            char *end;
            uint64_t v = conversion == 'd' || conversion == 'i' ? (uint64_t)strtol(text, &end, base)
                                                                : strtoul(text, &end, base);
            if (end == text) return c == EOF && !any_input ? EOF : assigned;
            /* Give back what the number did not use (as "12abc" with %d). */
            give_back(s, end);
            if (store) {
                if (conversion == 'p') *va_arg(args, void **) = (void *)v;
                else store_int(va_arg(args, void *), size, v);
            }
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            while (n < width && n < (int)sizeof(text) - 1 && (c = next(s)) != EOF) {
                bool ok = isalnum(c) || c == '.' || c == '+' || c == '-';
                if ((c == '+' || c == '-') && n > 0 && (text[n - 1] | 32) != 'e' && (text[n - 1] | 32) != 'p') ok = false;
                if (!ok) break;
                text[n++] = (char)c;
                c = 0;
            }
            if (c != 0) back(s, c);
            text[n] = '\0';
            char *end;
            double v = strtod(text, &end);
            if (end == text) return c == EOF && !any_input ? EOF : assigned;
            give_back(s, end);
            if (store) {
                if (size == 1) *va_arg(args, double *) = v;
                else if (size == 2) *va_arg(args, long double *) = v;
                else *va_arg(args, float *) = (float)v;
            }
            break;
        }
        default:
            return assigned;
        }
        any_input = true;
        if (store) assigned++;
    }
    return assigned;
}

int vsscanf(const char *text, const char *format, va_list args) {
    struct source s = { text, NULL, 0, -1 };
    return scan(&s, format, args);
}

int sscanf(const char *text, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int n = vsscanf(text, format, args);
    va_end(args);
    return n;
}

static int vfscanf(FILE *f, const char *format, va_list args) {
    struct source s = { NULL, f, 0, -1 };
    __stdio_lock(f);
    int n = scan(&s, format, args);
    if (s.pending >= 0 && f->ungot < 0) f->ungot = s.pending;
    __stdio_unlock(f);
    return n;
}

int fscanf(FILE *f, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int n = vfscanf(f, format, args);
    va_end(args);
    return n;
}

int scanf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    int n = vfscanf(stdin, format, args);
    va_end(args);
    return n;
}
