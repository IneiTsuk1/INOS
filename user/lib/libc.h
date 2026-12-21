/* A small C library for user programs: strings, printf, malloc, and
   POSIX wrappers for every system call. Every program is linked with it
   (the .c files in user/lib), but only the functions it uses end up in
   its file. This header brings in all of it; the POSIX headers (unistd.h,
   fcntl.h, sys/wait.h ...) can also be included one by one. Programs never
   need a system call number: sys/syscall.h is the library's own. */
#pragma once
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "errno.h"
#include "unistd.h"
#include "fcntl.h"
#include "dirent.h"
#include "poll.h"
#include "pthread.h"
#include "sched.h"
#include "signal.h"
#include "time.h"
#include "sys/mman.h"
#include "sys/random.h"
#include "sys/reboot.h"
#include "sys/resource.h"
#include "sys/stat.h"
#include "sys/sysinfo.h"
#include "sys/time.h"
#include "sys/types.h"
#include "sys/utsname.h"
#include "sys/wait.h"
#include "inos.h"

/* ---- Strings and memory (string.c) ---- */
size_t strlen(const char *s);
size_t strnlen(const char *s, size_t max);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strcpy(char *to, const char *from);
char *strncpy(char *to, const char *from, size_t n);
char *strcat(char *to, const char *from);
char *strchr(const char *s, int c);
char *strrchr(const char *s, int c);
char *strstr(const char *haystack, const char *needle);
char *strdup(const char *s);
char *strtok_r(char *s, const char *separators, char **saved);
size_t strspn(const char *s, const char *accept);
size_t strcspn(const char *s, const char *reject);
void *memcpy(void *to, const void *from, size_t n);
void *memmove(void *to, const void *from, size_t n);
void *memset(void *to, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
void *memchr(const void *s, int c, size_t n);

static inline int isdigit(int c) { return c >= '0' && c <= '9'; }
static inline int isspace(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
static inline int isupper(int c) { return c >= 'A' && c <= 'Z'; }
static inline int islower(int c) { return c >= 'a' && c <= 'z'; }
static inline int isalpha(int c) { return isupper(c) || islower(c); }
static inline int isalnum(int c) { return isalpha(c) || isdigit(c); }
static inline int isxdigit(int c) { return isdigit(c) || ((c | 32) >= 'a' && (c | 32) <= 'f'); }
static inline int toupper(int c) { return islower(c) ? c - 32 : c; }
static inline int tolower(int c) { return isupper(c) ? c + 32 : c; }

/* ---- Numbers and the rest of stdlib (stdlib.c) ---- */
int atoi(const char *s);
long atol(const char *s);
long strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
static inline int abs(int x) { return x < 0 ? -x : x; }
static inline long labs(long x) { return x < 0 ? -x : x; }
int rand(void);                     /* 0 to RAND_MAX */
void srand(unsigned seed);
#define RAND_MAX 0x7FFFFFFF
void qsort(void *base, size_t count, size_t size, int (*compare)(const void *, const void *));
__attribute__((noreturn)) void abort(void);
__attribute__((noreturn)) void exit(int code);
char *getenv(const char *name);
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);

/* ---- The heap (malloc.c), on brk ---- */
void *malloc(size_t size);
void free(void *p);
void *calloc(size_t count, size_t size);
void *realloc(void *p, size_t size);

/* How the heap is doing: bytes in use and pages taken from the kernel. */
struct malloc_stats {
    uint64_t in_use, blocks, heap_bytes;
};
void malloc_stats(struct malloc_stats *out);

/* ---- Formatted output (stdio.c) ----
   %d %i %u %x %X %o %c %s %p %%, with flags - 0 + space, a width and a
   precision (also as *), and the sizes hh h l ll z. No floating point:
   programs are built without SSE. */
int printf(const char *format, ...) __attribute__((format(printf, 1, 2)));
int dprintf(int file, const char *format, ...) __attribute__((format(printf, 2, 3)));
int sprintf(char *out, const char *format, ...) __attribute__((format(printf, 2, 3)));
int snprintf(char *out, size_t size, const char *format, ...) __attribute__((format(printf, 3, 4)));
int vprintf(const char *format, va_list args);
int vdprintf(int file, const char *format, va_list args);
int vsnprintf(char *out, size_t size, const char *format, va_list args);
int puts(const char *s);            /* s and a newline, to standard output */
int putchar(int c);
int getchar(void);                  /* from standard input; -1 at the end */
/* Read a line (without its '\n') into `line`. -1 at the end of input. */
int64_t read_line(char *line, size_t size);
#define EOF (-1)
int rename(const char *from, const char *to);

