/* Strings and memory. clang may call memcpy and memset itself, for
   struct copies and loops it recognises. Both move 8 bytes per step, then
   the last 0-7 (like the kernel's): rep movsq is fast on every CPU, and
   much faster than rep movsb under QEMU's TCG. */
#include "libc.h"

void *memcpy(void *to, const void *from, size_t n) {
    void *t = to;
    size_t words = n / 8, bytes = n % 8;
    __asm__ volatile ("rep movsq" : "+D"(t), "+S"(from), "+c"(words) : : "memory");
    __asm__ volatile ("rep movsb" : "+D"(t), "+S"(from), "+c"(bytes) : : "memory");
    return to;
}

void *memmove(void *to, const void *from, size_t n) {
    unsigned char *d = to;
    const unsigned char *s = from;
    if (d <= s || d >= s + n) return memcpy(to, from, n);
    /* Overlapping, with the copy ahead: go backwards. */
    d += n - 1;
    s += n - 1;
    __asm__ volatile ("std; rep movsb; cld" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return to;
}

void *memset(void *to, int c, size_t n) {
    void *t = to;
    uint64_t pattern = 0x0101010101010101ull * (unsigned char)c;
    size_t words = n / 8, bytes = n % 8;
    __asm__ volatile ("rep stosq" : "+D"(t), "+c"(words) : "a"(pattern) : "memory");
    __asm__ volatile ("rep stosb" : "+D"(t), "+c"(bytes) : "a"(pattern) : "memory");
    return to;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = a, *y = b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) return x[i] - y[i];
    }
    return 0;
}

void *memchr(const void *s, int c, size_t n) {
    const unsigned char *p = s;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == (unsigned char)c) return (void *)(p + i);
    }
    return NULL;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

size_t strnlen(const char *s, size_t max) {
    size_t n = 0;
    while (n < max && s[n]) n++;
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
    for (; n; n--, a++, b++) {
        if (*a != *b || *a == '\0') return (unsigned char)*a - (unsigned char)*b;
    }
    return 0;
}

char *strcpy(char *to, const char *from) {
    char *start = to;
    while ((*to++ = *from++)) { }
    return start;
}

/* As in C: pads with '\0' up to n, and does NOT end the string if
   `from` is n bytes or longer. */
char *strncpy(char *to, const char *from, size_t n) {
    size_t i = 0;
    for (; i < n && from[i]; i++) to[i] = from[i];
    for (; i < n; i++) to[i] = '\0';
    return to;
}

char *strcat(char *to, const char *from) {
    strcpy(to + strlen(to), from);
    return to;
}

char *strchr(const char *s, int c) {
    for (;; s++) {
        if (*s == (char)c) return (char *)s;
        if (*s == '\0') return NULL;
    }
}

char *strrchr(const char *s, int c) {
    const char *last = NULL;
    for (;; s++) {
        if (*s == (char)c) last = s;
        if (*s == '\0') return (char *)last;
    }
}

char *strstr(const char *haystack, const char *needle) {
    size_t n = strlen(needle);
    for (; *haystack; haystack++) {
        if (strncmp(haystack, needle, n) == 0) return (char *)haystack;
    }
    return n == 0 ? (char *)haystack : NULL;
}

char *strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *copy = malloc(n);
    if (copy) memcpy(copy, s, n);
    return copy;
}

size_t strspn(const char *s, const char *accept) {
    size_t n = 0;
    while (s[n] && strchr(accept, s[n])) n++;
    return n;
}

size_t strcspn(const char *s, const char *reject) {
    size_t n = 0;
    while (s[n] && !strchr(reject, s[n])) n++;
    return n;
}

/* Split `s` into words: the first call passes the string, later ones NULL. */
char *strtok_r(char *s, const char *separators, char **saved) {
    if (s == NULL) s = *saved;
    s += strspn(s, separators);
    if (*s == '\0') {
        *saved = s;
        return NULL;
    }
    char *end = s + strcspn(s, separators);
    if (*end) *end++ = '\0';
    *saved = end;
    return s;
}
