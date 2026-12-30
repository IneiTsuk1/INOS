/* libctest: checks the C library (user/lib): printf's formats, strings,
   numbers, qsort and malloc. "libctest bench" also times malloc/free.
   Exits with the number of failures. */
#include "libc.h"

static int failures;

static void same(const char *got, const char *want, const char *what) {
    if (strcmp(got, want) != 0) {
        printf("  %s: got \"%s\", want \"%s\"  FAILED\n", what, got, want);
        failures++;
    }
}

static void check(bool ok, const char *what) {
    if (!ok) {
        printf("  %s  FAILED\n", what);
        failures++;
    }
}

static void test_printf(void) {
    char b[128];
    snprintf(b, sizeof(b), "%d %i %u", -42, 7, 3000000000u);          same(b, "-42 7 3000000000", "%d %i %u");
    snprintf(b, sizeof(b), "%x %X %o %p", 255, 255, 8, (void *)0x1000); same(b, "ff FF 10 0x1000", "%x %X %o %p");
    snprintf(b, sizeof(b), "[%5d|%-5d|%05d]", 42, 42, -42);           same(b, "[   42|42   |-0042]", "widths");
    snprintf(b, sizeof(b), "[%+d|% d|%.3d]", 5, 5, 5);                same(b, "[+5| 5|005]", "flags");
    snprintf(b, sizeof(b), "[%s|%.2s|%6s|%-6s]", "abc", "abc", "abc", "abc");
    same(b, "[abc|ab|   abc|abc   ]", "strings");
    snprintf(b, sizeof(b), "%ld %llu %zu", -9000000000l, 18446744073709551615ull, (size_t)12);
    same(b, "-9000000000 18446744073709551615 12", "long sizes");
    snprintf(b, sizeof(b), "%hhd %hu %c%c %%", 300, 70000, 'o', 'k');  same(b, "44 4464 ok %", "short sizes");
    snprintf(b, sizeof(b), "%*d|%-*d|%.*s", 4, 1, 3, 2, 1, "xyz");    same(b, "   1|2  |x", "star");
    check(snprintf(b, 4, "%s", "truncated") == 9 && strcmp(b, "tru") == 0, "snprintf truncates");
    snprintf(b, sizeof(b), "%s", (char *)0);                          same(b, "(null)", "null string");
}

static void test_strings(void) {
    char b[64];
    check(strlen("hello") == 5 && strcmp("a", "b") < 0 && strncmp("abcx", "abcy", 3) == 0, "strlen/strcmp");
    strcpy(b, "foo");
    strcat(b, "bar");
    same(b, "foobar", "strcpy + strcat");
    check(strchr(b, 'b') == b + 3 && strrchr("a/b/c", '/') != NULL && strstr(b, "oba") == b + 2, "strchr/strstr");
    char text[] = "  one two  three ";
    char *saved, *words[4];
    int n = 0;
    for (char *w = strtok_r(text, " ", &saved); w && n < 4; w = strtok_r(NULL, " ", &saved)) words[n++] = w;
    check(n == 3 && strcmp(words[2], "three") == 0, "strtok_r");
    char overlap[] = "abcdef";
    memmove(overlap + 2, overlap, 4);
    same(overlap, "ababcd", "memmove backwards");
    check(atoi("-123") == -123 && strtol("0x1f", NULL, 0) == 31 && strtoul("777", NULL, 8) == 511,
          "atoi/strtol");
    char *end;
    check(strtol("  42abc", &end, 10) == 42 && *end == 'a', "strtol end");
    char *copy = strdup("duplicate");
    same(copy, "duplicate", "strdup");
    free(copy);
}

static int compare_ints(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

static void test_qsort(void) {
    static int v[1000];
    srand(1);
    for (int i = 0; i < 1000; i++) v[i] = rand() % 500;
    qsort(v, 1000, sizeof(int), compare_ints);
    bool sorted = true;
    for (int i = 1; i < 1000; i++) if (v[i - 1] > v[i]) sorted = false;
    check(sorted, "qsort sorts 1000 numbers");
}

/* Random sizes, random order, each block filled with a pattern that is
   checked before it is freed: overlapping blocks would break it. */
static void test_malloc(void) {
    enum { SLOTS = 512 };
    static unsigned char *blocks[SLOTS];
    static size_t sizes[SLOTS];
    srand(7);
    bool ok = true;
    for (int round = 0; round < 20000; round++) {
        int i = rand() % SLOTS;
        if (blocks[i]) {
            for (size_t k = 0; k < sizes[i]; k++) if (blocks[i][k] != (unsigned char)(i + k)) ok = false;
            if (rand() % 4 == 0 && sizes[i] < 4096) {   /* sometimes grow it instead */
                size_t bigger = sizes[i] * 2 + 1;
                unsigned char *moved = realloc(blocks[i], bigger);
                if (moved == NULL) { ok = false; break; }
                blocks[i] = moved;
                for (size_t k = sizes[i]; k < bigger; k++) blocks[i][k] = (unsigned char)(i + k);
                sizes[i] = bigger;
                continue;
            }
            free(blocks[i]);
            blocks[i] = NULL;
        } else {
            size_t size = rand() % 4 == 0 ? 1 + rand() % 8000 : 1 + rand() % 200;
            blocks[i] = malloc(size);
            if (blocks[i] == NULL || ((uint64_t)blocks[i] & 15)) { ok = false; break; }
            sizes[i] = size;
            for (size_t k = 0; k < size; k++) blocks[i][k] = (unsigned char)(i + k);
        }
    }
    check(ok, "malloc/realloc/free: 20000 random steps, no overlaps, 16-aligned");
    for (int i = 0; i < SLOTS; i++) free(blocks[i]);
    struct malloc_stats st;
    malloc_stats(&st);
    check(st.in_use == 0 && st.blocks == 0, "everything freed");
    /* All free again: one big block should fit in what the heap has. */
    void *big = malloc(st.heap_bytes / 2);
    struct malloc_stats after;
    malloc_stats(&after);
    check(big != NULL && after.heap_bytes == st.heap_bytes, "free blocks merged back together");
    free(big);
    printf("  heap: %lu KiB from the kernel\n", st.heap_bytes / 1024);
}

static inline uint64_t rdtsc(void) {
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

static void bench(void) {
    enum { N = 100000 };
    static void *p[64];
    uint64_t start_ms = uptime(), start = rdtsc();
    for (int i = 0; i < N; i++) {
        int slot = i & 63;
        free(p[slot]);
        p[slot] = malloc(16 + (i * 7) % 240);
    }
    uint64_t cycles = rdtsc() - start, ms = uptime() - start_ms;
    printf("malloc+free: %d pairs in %lu ms, %lu cycles each\n", N, ms, cycles / N);
}

int main(void) {
    char arguments[16];
    args(arguments, sizeof(arguments));
    if (strcmp(arguments, "bench") == 0) {
        bench();
        return 0;
    }
    test_printf();
    test_strings();
    test_qsort();
    test_malloc();
    printf("libctest: %d failure%s\n", failures, failures == 1 ? "" : "s");
    return failures;
}
