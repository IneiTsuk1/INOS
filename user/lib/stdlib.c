/* Numbers, random numbers, sorting. */
#include "libc.h"

unsigned long strtoul(const char *s, char **end, int base) {
    while (isspace(*s)) s++;
    if (*s == '+') s++;
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] | 32) == 'x' && isxdigit(s[2])) {
        s += 2;
        base = 16;
    } else if (base == 0) {
        base = s[0] == '0' ? 8 : 10;
    }
    unsigned long value = 0;
    for (;; s++) {
        int digit = isdigit(*s) ? *s - '0' : isalpha(*s) ? (*s | 32) - 'a' + 10 : 99;
        if (digit >= base) break;
        value = value * base + digit;
    }
    if (end) *end = (char *)s;
    return value;
}

long strtol(const char *s, char **end, int base) {
    while (isspace(*s)) s++;
    bool negative = *s == '-';
    if (negative) s++;
    unsigned long value = strtoul(s, end, base);
    return negative ? -(long)value : (long)value;
}

long long strtoll(const char *s, char **end, int base) { return strtol(s, end, base); }
unsigned long long strtoull(const char *s, char **end, int base) { return strtoul(s, end, base); }
long atol(const char *s) { return strtol(s, NULL, 10); }
long long atoll(const char *s) { return strtol(s, NULL, 10); }
double atof(const char *s) { return strtod(s, NULL); }
int atoi(const char *s) { return (int)strtol(s, NULL, 10); }

/* xorshift64*: small, fast, and good enough for programs. */
static uint64_t random_state = 0x9E3779B97F4A7C15ull;

void srand(unsigned seed) {
    random_state = seed ? (uint64_t)seed * 0x9E3779B97F4A7C15ull : 0x9E3779B97F4A7C15ull;
}

int rand(void) {
    random_state ^= random_state >> 12;
    random_state ^= random_state << 25;
    random_state ^= random_state >> 27;
    return (int)((random_state * 0x2545F4914F6CDD1Dull) >> 33);
}

static void swap_bytes(char *a, char *b, size_t size) {
    while (size--) {
        char t = *a;
        *a++ = *b;
        *b++ = t;
    }
}

/* Quicksort (median of three), with insertion sort for short runs. */
void qsort(void *base, size_t count, size_t size, int (*compare)(const void *, const void *)) {
    char *a = base;
    while (count > 8) {
        char *mid = a + (count / 2) * size, *last = a + (count - 1) * size;
        if (compare(mid, a) < 0) swap_bytes(mid, a, size);
        if (compare(last, mid) < 0) swap_bytes(last, mid, size);
        if (compare(mid, a) < 0) swap_bytes(mid, a, size);
        swap_bytes(mid, a, size);                 /* the pivot goes first */
        size_t i = 1, j = count - 1;
        for (;;) {
            while (i <= j && compare(a + i * size, a) < 0) i++;
            while (j >= i && compare(a + j * size, a) > 0) j--;
            if (i >= j) break;
            swap_bytes(a + i * size, a + j * size, size);
            i++, j--;
        }
        swap_bytes(a, a + j * size, size);
        /* Recurse into the smaller side, loop on the bigger: a short stack. */
        if (j < count - j - 1) {
            qsort(a, j, size, compare);
            a += (j + 1) * size;
            count -= j + 1;
        } else {
            qsort(a + (j + 1) * size, count - j - 1, size, compare);
            count = j;
        }
    }
    for (size_t i = 1; i < count; i++) {
        for (size_t k = i; k > 0 && compare(a + (k - 1) * size, a + k * size) > 0; k--) {
            swap_bytes(a + (k - 1) * size, a + k * size, size);
        }
    }
}

void abort(void) {
    print_error("abort\n");
    signal(SIGABRT, SIG_DFL);       /* POSIX: SIGABRT ends it, even if caught */
    sigset_t set = 1ull << (SIGABRT - 1);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    raise(SIGABRT);
    _exit(128 + SIGABRT);           /* not reached */
}

void *bsearch(const void *key, const void *base, size_t count, size_t size,
              int (*compare)(const void *, const void *)) {
    const char *low = base;
    while (count > 0) {
        const char *middle = low + (count / 2) * size;
        int c = compare(key, middle);
        if (c == 0) return (void *)middle;
        if (c > 0) {
            low = middle + size;
            count -= count / 2 + 1;
        } else {
            count /= 2;
        }
    }
    return NULL;
}

/* An absolute path with no ".", ".." or repeated '/' (symbolic links are
   not followed). It must exist. */
char *realpath(const char *path, char *resolved) {
    char joined[4096];
    if (path[0] == '/') {
        if (strlen(path) >= sizeof(joined)) return errno = ENAMETOOLONG, NULL;
        strcpy(joined, path);
    } else {
        if (getcwd(joined, sizeof(joined)) == NULL) return NULL;
        size_t n = strlen(joined);
        if (n + 1 + strlen(path) >= sizeof(joined)) return errno = ENAMETOOLONG, NULL;
        joined[n] = '/';
        strcpy(joined + n + 1, path);
    }
    char out[4096];
    size_t used = 0;
    char *saved, *part = strtok_r(joined, "/", &saved);
    for (; part; part = strtok_r(NULL, "/", &saved)) {
        if (strcmp(part, ".") == 0) continue;
        if (strcmp(part, "..") == 0) {
            while (used > 0 && out[used - 1] != '/') used--;
            if (used > 0) used--;
            continue;
        }
        size_t n = strlen(part);
        if (used + 1 + n >= sizeof(out)) return errno = ENAMETOOLONG, NULL;
        out[used++] = '/';
        memcpy(out + used, part, n);
        used += n;
    }
    if (used == 0) out[used++] = '/';
    out[used] = '\0';
    struct stat st;
    if (stat(out, &st) < 0) return NULL;
    if (resolved == NULL) return strdup(out);
    strcpy(resolved, out);
    return resolved;
}
