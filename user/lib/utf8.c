#include "utf8.h"
#include <stdint.h>

int utf8_next(const char **s) {
    const uint8_t *p = (const uint8_t *)*s;
    int c = p[0], more = 0, least = 0;
    if (c == 0) return 0;
    if (c < 0x80) {
        *s += 1;
        return c;
    }
    if (c >= 0xC2 && c < 0xE0) { more = 1; least = 0x80; c &= 0x1F; }
    else if (c >= 0xE0 && c < 0xF0) { more = 2; least = 0x800; c &= 0x0F; }
    else if (c >= 0xF0 && c < 0xF5) { more = 3; least = 0x10000; c &= 0x07; }
    int i = 1;
    for (; i <= more && (p[i] & 0xC0) == 0x80; i++) c = c << 6 | (p[i] & 0x3F);     /* a '\0' ends it too */
    *s += i;
    if (more == 0 || i <= more || c < least || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) return UTF8_BAD;
    return c;
}

int utf8_put(char out[4], int c) {
    if (c < 0 || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) c = UTF8_BAD;
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    int n = c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    for (int i = n - 1; i > 0; i--, c >>= 6) out[i] = (char)(0x80 | (c & 0x3F));
    out[0] = (char)((n == 2 ? 0xC0 : n == 3 ? 0xE0 : 0xF0) | c);
    return n;
}

size_t utf8_after(const char *s, size_t at) {
    const char *p = s + at;
    utf8_next(&p);
    return (size_t)(p - s);
}

size_t utf8_before(const char *s, size_t at) {
    /* At most three bytes back, if the character there ends where we are. */
    for (size_t back = 4; back > 1; back--) {
        if (back <= at && utf8_after(s, at - back) == at) return at - back;
    }
    return at > 0 ? at - 1 : 0;
}

size_t utf8_count(const char *s, size_t n) {
    size_t count = 0;
    const char *p = s;
    while (p < s + n && utf8_next(&p)) count++;
    return count;
}
