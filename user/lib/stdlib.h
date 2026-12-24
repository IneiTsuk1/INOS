/* Numbers, the heap, the environment and ending the program. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1
#define RAND_MAX 0x7FFFFFFF
#define MB_CUR_MAX 1

int atoi(const char *s);
long atol(const char *s);
long long atoll(const char *s);
double atof(const char *s);
long strtol(const char *s, char **end, int base);
long long strtoll(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
unsigned long long strtoull(const char *s, char **end, int base);
/* Decimal and hex ("0x1.8p3") numbers, inf and nan (strtod.c). */
double strtod(const char *s, char **end);
float strtof(const char *s, char **end);
long double strtold(const char *s, char **end);

static inline int abs(int x) { return x < 0 ? -x : x; }
static inline long labs(long x) { return x < 0 ? -x : x; }
static inline long long llabs(long long x) { return x < 0 ? -x : x; }
typedef struct { int quot, rem; } div_t;
typedef struct { long quot, rem; } ldiv_t;
static inline div_t div(int a, int b) { return (div_t){ a / b, a % b }; }
static inline ldiv_t ldiv(long a, long b) { return (ldiv_t){ a / b, a % b }; }

int rand(void);                     /* 0 to RAND_MAX */
void srand(unsigned seed);
void qsort(void *base, size_t count, size_t size, int (*compare)(const void *, const void *));
void *bsearch(const void *key, const void *base, size_t count, size_t size,
              int (*compare)(const void *, const void *));

/* exit runs the atexit functions (last first) and flushes every FILE;
   _Exit and _exit do neither. */
__attribute__((noreturn)) void abort(void);
__attribute__((noreturn)) void exit(int code);
__attribute__((noreturn)) void _Exit(int code);
int atexit(void (*function)(void));

char *getenv(const char *name);
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
/* Run `command` with /bin/sh -c and wait for it: its wait status, or -1.
   system(NULL) says whether there is a shell. */
int system(const char *command);
/* A new file from a template ending in XXXXXX, opened for reading and
   writing; the X's become its name. */
int mkstemp(char *template_name);
char *mkdtemp(char *template_name);
#define PATH_MAX 4096               /* a buffer this big holds what realpath gives */
char *realpath(const char *path, char *resolved);

/* The heap (malloc.c), on brk. */
void *malloc(size_t size);
void free(void *p);
void *calloc(size_t count, size_t size);
void *realloc(void *p, size_t size);

/* How the heap is doing: bytes in use and pages taken from the kernel. */
struct malloc_stats {
    uint64_t in_use, blocks, heap_bytes;
};
void malloc_stats(struct malloc_stats *out);
