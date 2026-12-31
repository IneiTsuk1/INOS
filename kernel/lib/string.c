#include "string.h"
#include <stdint.h>

/* memset, memcpy and memmove move 8 bytes per step with the string
   instructions (rep stosq, rep movsq), then finish the last 0-7 bytes one at
   a time. A byte loop moves one byte per step, and these run under every
   file read, every copy to and from a program, and every window a program
   draws. Kernel code may not use SSE (-mno-sse), so 8 bytes is the widest
   step there is; on CPUs with "fast strings" the CPU itself copies far more
   per cycle inside rep movs.

   no_builtin stops clang from spotting the copy loop in memmove and
   turning it into a call to memmove itself. */

__attribute__((no_builtin))
void *memset(void *dest, int value, size_t count) {
    void *d = dest;
    uint64_t pattern = 0x0101010101010101ull * (uint8_t)value;   /* the byte, 8 times */
    size_t words = count / 8, bytes = count % 8;
    __asm__ volatile ("rep stosq" : "+D"(d), "+c"(words) : "a"(pattern) : "memory");
    __asm__ volatile ("rep stosb" : "+D"(d), "+c"(bytes) : "a"(pattern) : "memory");
    return dest;
}

__attribute__((no_builtin))
void *memcpy(void *dest, const void *src, size_t count) {
    void *d = dest;
    size_t words = count / 8, bytes = count % 8;
    __asm__ volatile ("rep movsq" : "+D"(d), "+S"(src), "+c"(words) : : "memory");
    __asm__ volatile ("rep movsb" : "+D"(d), "+S"(src), "+c"(bytes) : : "memory");
    return dest;
}

/* Like memcpy, but safe when the two areas overlap. */
__attribute__((no_builtin))
void *memmove(void *dest, const void *src, size_t count) {
    uint8_t *d = dest;
    const uint8_t *s = src;
    /* Copying forwards is safe unless dest starts inside src. */
    if (d <= s || d >= s + count) return memcpy(dest, src, count);
    /* Backwards: the last 0-7 bytes, then 8 at a time. (Not with std; rep
       movsq: an interrupt could arrive with the direction flag set.) */
    while (count % 8) {
        count--;
        d[count] = s[count];
    }
    typedef uint64_t __attribute__((may_alias, aligned(1))) word;
    for (size_t i = count / 8; i > 0; i--) {
        ((word *)d)[i - 1] = ((const word *)s)[i - 1];
    }
    return dest;
}

int memcmp(const void *a, const void *b, size_t count) {
    const uint8_t *x = a, *y = b;
    for (size_t i = 0; i < count; i++) {
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    }
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (a[i] != b[i] || a[i] == '\0') return (unsigned char)a[i] - (unsigned char)b[i];
    }
    return 0;
}
