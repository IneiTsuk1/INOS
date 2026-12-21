/* printf and friends. Everything is formatted by one function that hands
   its output to a sink: a buffer (snprintf), or a file (printf), which is
   written in chunks of 256 bytes, so one printf is usually one system call. */
#include "libc.h"

struct sink {
    char *buffer;                   /* snprintf: the caller's buffer   */
    size_t size, used;              /* its size, and characters so far */
    int file;                       /* printf: the file; -1 for a buffer */
    char chunk[256];
    size_t in_chunk;
};

static void flush(struct sink *s) {
    if (s->file >= 0 && s->in_chunk) write_file(s->file, s->chunk, s->in_chunk);
    s->in_chunk = 0;
}

static void put(struct sink *s, char c) {
    if (s->file >= 0) {
        if (s->in_chunk == sizeof(s->chunk)) flush(s);
        s->chunk[s->in_chunk++] = c;
    } else if (s->used + 1 < s->size) {
        s->buffer[s->used] = c;
    }
    s->used++;                      /* counts all of it, as C asks */
}

static void put_padding(struct sink *s, char c, int count) {
    while (count-- > 0) put(s, c);
}

static void format(struct sink *s, const char *f, va_list args) {
    for (; *f; f++) {
        if (*f != '%') {
            put(s, *f);
            continue;
        }
        f++;
        bool left = false, plus = false, space = false, zero = false;
        for (;; f++) {
            if (*f == '-') left = true;
            else if (*f == '+') plus = true;
            else if (*f == ' ') space = true;
            else if (*f == '0') zero = true;
            else break;
        }
        int width = 0, precision = -1;
        if (*f == '*') {
            width = va_arg(args, int);
            if (width < 0) left = true, width = -width;
            f++;
        } else {
            while (isdigit(*f)) width = width * 10 + (*f++ - '0');
        }
        if (*f == '.') {
            f++;
            precision = 0;
            if (*f == '*') {
                precision = va_arg(args, int);
                f++;
            } else {
                while (isdigit(*f)) precision = precision * 10 + (*f++ - '0');
            }
        }
        int size = 0;                       /* -2 hh, -1 h, 0 int, 1 long */
        if (*f == 'h') size = f[1] == 'h' ? (f++, -2) : -1, f++;
        else if (*f == 'l') size = 1, f += f[1] == 'l' ? 2 : 1;
        else if (*f == 'z') size = 1, f++;

        char digits[24];
        const char *text = digits;
        int length = 0;
        char sign = 0;
        const char *prefix = "";
        switch (*f) {
        case 'd': case 'i': {
            int64_t v = size == 1 ? va_arg(args, long) : va_arg(args, int);
            if (size == -1) v = (short)v;
            if (size == -2) v = (signed char)v;
            uint64_t u = v < 0 ? -(uint64_t)v : (uint64_t)v;
            sign = v < 0 ? '-' : plus ? '+' : space ? ' ' : 0;
            do digits[sizeof(digits) - ++length] = '0' + u % 10; while (u /= 10);
            text = digits + sizeof(digits) - length;
            break;
        }
        case 'u': case 'x': case 'X': case 'o': case 'p': {
            uint64_t u = *f == 'p' ? (uint64_t)va_arg(args, void *)
                       : size == 1 ? va_arg(args, unsigned long) : va_arg(args, unsigned);
            if (size == -1) u = (unsigned short)u;
            if (size == -2) u = (unsigned char)u;
            unsigned base = *f == 'o' ? 8 : *f == 'u' ? 10 : 16;
            const char *set = *f == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            if (*f == 'p') prefix = "0x";
            do digits[sizeof(digits) - ++length] = set[u % base]; while (u /= base);
            text = digits + sizeof(digits) - length;
            break;
        }
        case 'c':
            digits[0] = (char)va_arg(args, int);
            length = 1;
            precision = -1;
            break;
        case 's':
            text = va_arg(args, const char *);
            if (text == NULL) text = "(null)";
            length = precision >= 0 ? (int)strnlen(text, precision) : (int)strlen(text);
            precision = -1;
            break;
        case '%':
            put(s, '%');
            continue;
        case '\0':
            return;
        default:                            /* unknown: print it as it is */
            put(s, '%');
            put(s, *f);
            continue;
        }
        /* A number's precision is its least number of digits. */
        int zeros = precision > length ? precision - length : 0;
        if (precision >= 0) zero = false;
        int total = length + zeros + (sign != 0) + (int)strlen(prefix);
        if (!left && !zero) put_padding(s, ' ', width - total);
        if (sign) put(s, sign);
        for (const char *p = prefix; *p; p++) put(s, *p);
        if (!left && zero) put_padding(s, '0', width - total);
        put_padding(s, '0', zeros);
        for (int i = 0; i < length; i++) put(s, text[i]);
        if (left) put_padding(s, ' ', width - total);
    }
}

int vsnprintf(char *out, size_t size, const char *f, va_list args) {
    struct sink s = { out, size, 0, -1, {0}, 0 };
    format(&s, f, args);
    if (size) out[s.used < size ? s.used : size - 1] = '\0';
    return (int)s.used;
}

int snprintf(char *out, size_t size, const char *f, ...) {
    va_list args;
    va_start(args, f);
    int n = vsnprintf(out, size, f, args);
    va_end(args);
    return n;
}

int sprintf(char *out, const char *f, ...) {
    va_list args;
    va_start(args, f);
    int n = vsnprintf(out, (size_t)-1 / 2, f, args);
    va_end(args);
    return n;
}

int vdprintf(int file, const char *f, va_list args) {
    struct sink s = { NULL, 0, 0, file, {0}, 0 };
    format(&s, f, args);
    flush(&s);
    return (int)s.used;
}

int vprintf(const char *f, va_list args) {
    return vdprintf(STDOUT, f, args);
}

int printf(const char *f, ...) {
    va_list args;
    va_start(args, f);
    int n = vdprintf(STDOUT, f, args);
    va_end(args);
    return n;
}

int dprintf(int file, const char *f, ...) {
    va_list args;
    va_start(args, f);
    int n = vdprintf(file, f, args);
    va_end(args);
    return n;
}

int puts(const char *s) {
    size_t n = strlen(s);
    write_file(STDOUT, s, n);
    write_file(STDOUT, "\n", 1);
    return (int)n + 1;
}

int putchar(int c) {
    char ch = (char)c;
    write_file(STDOUT, &ch, 1);
    return c;
}

/* Standard input, read a buffer at a time. */
static char in_buffer[512];
static int64_t in_length, in_offset;

int getchar(void) {
    if (in_offset == in_length) {
        in_length = read(STDIN, in_buffer, sizeof(in_buffer));
        in_offset = 0;
        if (in_length <= 0) {
            in_length = 0;
            return EOF;
        }
    }
    return (unsigned char)in_buffer[in_offset++];
}

int64_t read_line(char *line, size_t size) {
    size_t n = 0;
    int c;
    while ((c = getchar()) != EOF && c != '\n') {
        if (n + 1 < size) line[n++] = (char)c;
    }
    if (size) line[n] = '\0';
    return c == EOF && n == 0 ? -1 : (int64_t)n;
}
