/* The unit tests' main program, and the host's side of unit.h. The only
   file here that uses the host's headers. */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "unit.h"

#define TESTS_MAX 64

static struct { const char *name; void (*run)(void); } tests[TESTS_MAX];
static int count, checks, failures;

void unit_add(const char *name, void (*run)(void)) {
    if (count == TESTS_MAX) {
        fprintf(stderr, "unit: more than %d tests: raise TESTS_MAX\n", TESTS_MAX);
        exit(2);
    }
    tests[count].name = name;
    tests[count++].run = run;
}

static void failed(const char *file, int line, const char *what) {
    failures++;
    printf("  FAILED %s:%d: %s\n", file, line, what);
}

void unit_check(bool ok, const char *file, int line, const char *what) {
    checks++;
    if (!ok) failed(file, line, what);
}

void unit_check_int(long got, long want, const char *file, int line, const char *what) {
    checks++;
    if (got == want) return;
    failed(file, line, what);
    printf("         is %ld, should be %ld\n", got, want);
}

void unit_check_text(const char *got, const char *want, const char *file, int line, const char *what) {
    checks++;
    if (got && want && strcmp(got, want) == 0) return;
    if (got == want) return;
    failed(file, line, what);
    printf("         is \"%s\", should be \"%s\"\n", got ? got : "(null)", want ? want : "(null)");
}

uint64_t unit_random(void) {                    /* xorshift64* */
    static uint64_t state = 88172645463325252ull;
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545F4914F6CDD1Dull;
}

int host_snprintf(char *out, size_t size, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int n = vsnprintf(out, size, format, args);
    va_end(args);
    return n;
}

double host_strtod(const char *text, char **end) { return strtod(text, end); }

double host_math(const char *name, double x) {
    static const struct { const char *name; double (*function)(double); } all[] = {
        { "sqrt", sqrt }, { "exp", exp }, { "log", log }, { "sin", sin }, { "cos", cos },
        { "tan", tan }, { "atan", atan }, { "cbrt", cbrt }, { "log2", log2 }, { "log10", log10 },
        { "floor", floor }, { "ceil", ceil }, { "round", round }, { "trunc", trunc }, { "rint", rint },
    };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (strcmp(all[i].name, name) == 0) return all[i].function(x);
    }
    fprintf(stderr, "unit: host_math does not have %s\n", name);
    exit(2);
}

void host_gmtime(long t, int out[8]) {
    time_t when = t;
    struct tm tm;
    gmtime_r(&when, &tm);
    memcpy(out, (int[8]){ tm.tm_sec, tm.tm_min, tm.tm_hour, tm.tm_mday, tm.tm_mon, tm.tm_year,
                          tm.tm_wday, tm.tm_yday }, 8 * sizeof(int));
}

void *host_malloc(size_t size) { return malloc(size); }
void host_free(void *p) { free(p); }

int main(int argc, char **argv) {
    for (int i = 0; i < count; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        int before = failures;
        tests[i].run();
        printf("%s %s\n", failures == before ? "ok    " : "FAILED", tests[i].name);
    }
    printf("%s: %d checks, %d failed\n", argv[0], checks, failures);
    return failures ? 1 : 0;
}
