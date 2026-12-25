/* Unit tests of the code that needs no machine, built for the computer
   that builds inos (make unit; docs/testing.md). A test file includes this
   and headers of inos, never the host's: its strlen is then inos's own. */
#pragma once
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* TEST(name) { ... } defines a test; unit.c runs them all. */
#define TEST(id)                                                              \
    static void test_##id(void);                                              \
    __attribute__((constructor)) static void add_##id(void) { unit_add(#id, test_##id); } \
    static void test_##id(void)

#define CHECK(ok)            unit_check((ok), __FILE__, __LINE__, #ok)
#define CHECK_INT(got, want) unit_check_int((long)(got), (long)(want), __FILE__, __LINE__, #got)
#define CHECK_TEXT(got, want) unit_check_text((got), (want), __FILE__, __LINE__, #got)

void unit_add(const char *name, void (*run)(void));
void unit_check(bool ok, const char *file, int line, const char *what);
void unit_check_int(long got, long want, const char *file, int line, const char *what);
void unit_check_text(const char *got, const char *want, const char *file, int line, const char *what);

/* Random numbers, the same in every run. */
uint64_t unit_random(void);

/* The host's own C library, to compare with (and for memory). */
int host_snprintf(char *out, size_t size, const char *format, ...);
double host_strtod(const char *text, char **end);
double host_math(const char *name, double x);
void host_gmtime(long t, int out[8]);   /* the first 8 of struct tm */
void *host_malloc(size_t size);
void host_free(void *p);
