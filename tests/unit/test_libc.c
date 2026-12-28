/* The C library's functions that make no system calls, against known
   answers or the host's own C library. */
#include "unit.h"
#include "libc.h"
#include "crypt.h"
#include "fnmatch.h"
#include "inflate.h"
#include "log.h"
#include "math.h"
#include "servicelist.h"
#include "sha256.h"
#include "time.h"
#include "undo.h"
#include "utf8.h"

/* ---- What the library takes from the kernel ---------------------------------- */

#define HEAP (64ul << 20)
static char *heap;
static size_t heap_used;

void *sbrk(intptr_t more) {
    if (heap == NULL) heap = host_malloc(HEAP);
    if (more < 0 || heap_used + (size_t)more > HEAP) return (void *)-1;
    char *p = heap + 4096 - (uintptr_t)heap % 4096 + heap_used;
    heap_used += (size_t)more;
    return p;
}

void print_error(const char *text) { CHECK_TEXT(text, NULL); }
int pthread_mutex_lock(pthread_mutex_t *m) { (void)m; return 0; }
int pthread_mutex_unlock(pthread_mutex_t *m) { (void)m; return 0; }

/* ---- printf and numbers -------------------------------------------------------- */

static void same_format(const char *format, double x) {
    /* Not where %g rounds up to the next power of ten: there glibc forgets
       the zeros that # keeps (it prints 999999.5 as "1.e+06"). */
    if (x == 999999.5 && strcmp(format, "%#g") == 0) return;
    char ours[1200], theirs[1200];
    int a = snprintf(ours, sizeof(ours), format, x), b = host_snprintf(theirs, sizeof(theirs), format, x);
    CHECK_TEXT(ours, theirs);
    CHECK_INT(a, b);
}

static double any_double(void) {
    union { uint64_t bits; double x; } u = { .bits = unit_random() };
    return u.x;
}

TEST(printf_floats) {
    static const char *const formats[] = {
        "%f", "%e", "%g", "%.0f", "%.1f", "%.17g", "%+.3e", "%#.0f", "%015.4f", "%-20.2e|", "%#g", "%G", "%.30f", "% g",
    };
    static const double special[] = {
        0.0, -0.0, 1, -1, 0.5, 1.5, 2.5, 0.1, 1e23, 9.995, 999999.5, 1e-5, 123456789.0, 5e-324, 1.7976931348623157e308,
        2.2250738585072014e-308, __builtin_inf(), -__builtin_inf(),
    };
    for (size_t f = 0; f < sizeof(formats) / sizeof(formats[0]); f++) {
        for (size_t i = 0; i < sizeof(special) / sizeof(special[0]); i++) same_format(formats[f], special[i]);
        for (int i = 0; i < 200; i++) {
            double x = any_double();
            if (x == x) same_format(formats[f], x);
        }
    }
}

TEST(printf_others) {
    char out[64];
    snprintf(out, sizeof(out), "%-5d|%+d|%05d|%x|%#X|%o", 42, 42, -42, 255u, 255u, 8u);
    CHECK_TEXT(out, "42   |+42|-0042|ff|0XFF|10");
    snprintf(out, sizeof(out), "%.3s|%10s|%-6s|%c", "abcdef", "right", "left", 'x');
    CHECK_TEXT(out, "abc|     right|left  |x");
    snprintf(out, sizeof(out), "%*d|%.*s", 6, 7, 2, "xyz");
    CHECK_TEXT(out, "     7|xy");
    snprintf(out, sizeof(out), "%ld %lu %hhd", INT64_MIN, UINT64_MAX, 300);
    CHECK_TEXT(out, "-9223372036854775808 18446744073709551615 44");
    CHECK_INT(snprintf(out, 5, "123456789"), 9);        /* as long as it would be */
    CHECK_TEXT(out, "1234");
}

TEST(strtod_as_the_host) {
    static const char *const texts[] = {
        "0", "-0", "1", "3.14", ".5", "5.", "1e10", "1e-10", "1e400", "-1e400", "1e-400", "0x1p-3", "0x1.8p1", "inf",
        "9007199254740993", "2.2250738585072011e-308", "4.9e-324", "2.4703282292062328e-324",
        "0.500000000000000166533453693773481063544750213623046875", "1e", "1e+", "x", "", "  7 8", "+.e1",
    };
    char *ours, *theirs;
    for (size_t i = 0; i < sizeof(texts) / sizeof(texts[0]); i++) {
        double a = strtod(texts[i], &ours), b = host_strtod(texts[i], &theirs);
        unit_check(memcmp(&a, &b, 8) == 0 && ours == theirs, __FILE__, __LINE__, texts[i]);
    }
    char text[64];
    for (int i = 0; i < 3000; i++) {                    /* there and back again */
        double x = any_double();
        if (x != x) continue;
        host_snprintf(text, sizeof(text), i % 2 ? "%.17g" : "%.5e", x);
        double a = strtod(text, NULL), b = host_strtod(text, NULL);
        unit_check(memcmp(&a, &b, 8) == 0, __FILE__, __LINE__, text);
    }
}

TEST(scanf) {
    int a, b, n;
    char word[16];
    double d;
    CHECK_INT(sscanf("12, -7 name 2.5", "%d, %d %15s %lf", &a, &b, word, &d), 4);
    CHECK(a == 12 && b == -7 && d == 2.5);
    CHECK_TEXT(word, "name");
    CHECK_INT(sscanf("ff 077", "%x %i%n", (unsigned *)&a, &b, &n), 2);
    CHECK(a == 255 && b == 63 && n == 6);
    CHECK_INT(sscanf("abc123", "%[a-c]%d", word, &a), 2);
    CHECK_INT(sscanf("x", "%d", &a), 0);
    CHECK_INT(sscanf("", "%d", &a), -1);
}

/* The library promises a few units in the last place, not the last bit. */
static void near(const char *name, double (*function)(double), double x) {
    double ours = function(x), theirs = host_math(name, x);
    bool same = ours == theirs || (ours != ours && theirs != theirs) ||
                __builtin_fabs(ours - theirs) <= 4e-15 * __builtin_fabs(theirs) + 1e-300;
    char what[96];
    host_snprintf(what, sizeof(what), "%s(%.17g) = %.17g, not %.17g", name, x, ours, theirs);
    unit_check(same, __FILE__, __LINE__, what);
}

TEST(maths) {
    static const double places[] = { 0, -0.0, 0.5, -0.5, 1, -1, 1.5, 2.5, -2.5, 3, 10, 100.25, 1e-9, 700, 4503599627370497.0, 1e300 };
    for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
        double x = places[i];
        near("sqrt", sqrt, x);
        near("cbrt", cbrt, x);
        near("exp", exp, x);
        near("log", log, x);
        near("log2", log2, x);
        near("log10", log10, x);
        near("floor", floor, x);
        near("ceil", ceil, x);
        near("round", round, x);
        near("trunc", trunc, x);
        near("rint", rint, x);
        near("atan", atan, x);
        if (x < 1e10) near("sin", sin, x), near("cos", cos, x), near("tan", tan, x);
    }
}

/* ---- Memory --------------------------------------------------------------------------- */

TEST(malloc_random) {
    enum { SLOTS = 200 };
    static unsigned char *p[SLOTS];
    static size_t size[SLOTS];
    struct malloc_stats start, end;
    malloc_stats(&start);
    bool right = true, aligned = true;
    for (int round = 0; round < 40000; round++) {
        int i = (int)(unit_random() % SLOTS);
        if (p[i]) {
            right &= p[i][0] == (unsigned char)i && p[i][size[i] - 1] == (unsigned char)i;
            if (unit_random() % 3 == 0) {               /* another size: the start is kept */
                size_t n = 1 + unit_random() % 3000;
                p[i] = realloc(p[i], n);
                right &= p[i] && p[i][0] == (unsigned char)i;
                size[i] = n;
                p[i][n - 1] = (unsigned char)i;
                continue;
            }
            free(p[i]);
            p[i] = NULL;
        } else {
            size[i] = 1 + unit_random() % (unit_random() % 20 ? 600 : 100000);
            p[i] = malloc(size[i]);
            aligned &= (uintptr_t)p[i] % 16 == 0;
            memset(p[i], i, size[i]);
        }
    }
    for (int i = 0; i < SLOTS; i++) free(p[i]);
    malloc_stats(&end);
    CHECK(right);
    CHECK(aligned);
    CHECK_INT(end.in_use, start.in_use);
    CHECK_INT(end.blocks, start.blocks);
    CHECK(malloc(1ull << 50) == NULL);
    CHECK(calloc(1ull << 33, 1ull << 33) == NULL);      /* their product is 0 */
}

/* ---- Text ------------------------------------------------------------------------------- */

TEST(strings) {
    char text[32] = "a,,b;c", *saved;
    CHECK_TEXT(strtok_r(text, ",;", &saved), "a");
    CHECK_TEXT(strtok_r(NULL, ",;", &saved), "b");
    CHECK_TEXT(strtok_r(NULL, ",;", &saved), "c");
    CHECK(strtok_r(NULL, ",;", &saved) == NULL);
    char small[4];
    CHECK_INT(strlcpy(small, "abcdef", sizeof(small)), 6);
    CHECK_TEXT(small, "abc");
    CHECK_TEXT(strstr("aabaabaac", "aabaac"), "aabaac");
    CHECK(strstr("abc", "abcd") == NULL);
    CHECK_TEXT(strrchr("/a/b", '/'), "/b");
    CHECK(strcmp("a\x80", "a\x7F") > 0);                /* bytes are unsigned */
    CHECK_INT(strspn("aabc", "ab"), 3);
    CHECK_INT(strcasecmp("HeLLo", "hEllO"), 0);
}

TEST(utf8) {
    const char *s = "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80";
    CHECK_INT(utf8_count(s, strlen(s)), 4);
    CHECK_INT(utf8_next(&s), 'a');
    CHECK_INT(utf8_next(&s), 0xE9);
    CHECK_INT(utf8_next(&s), 0x20AC);
    CHECK_INT(utf8_next(&s), 0x1F600);
    CHECK_INT(utf8_next(&s), 0);
    static const char *const bad[] = { "\xC3", "\x80", "\xC0\x80", "\xED\xA0\x80", "\xF5\x80\x80\x80", "\xE2\x82" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {     /* cut short, too long, surrogates */
        const char *p = bad[i];
        CHECK_INT(utf8_next(&p), UTF8_BAD);
        CHECK(p > bad[i] && p <= bad[i] + strlen(bad[i]));
    }
    char out[4];
    bool right = true;
    for (int c = 1; c < 0x110000; c += 7) {
        if (c >= 0xD800 && c < 0xE000) continue;
        char text[5] = { 0 };
        int n = utf8_put(out, c);
        memcpy(text, out, (size_t)n);
        const char *p = text;
        right &= utf8_next(&p) == c && p == text + n;
    }
    CHECK(right);
}

TEST(fnmatch) {
    CHECK_INT(fnmatch("*.[ch]", "main.c", 0), 0);
    CHECK_INT(fnmatch("*.[!ch]", "main.c", 0), FNM_NOMATCH);
    CHECK_INT(fnmatch("a\\*", "a*", 0), 0);
    CHECK_INT(fnmatch("a\\*", "ab", 0), FNM_NOMATCH);
    CHECK_INT(fnmatch("*", ".hidden", FNM_PERIOD), FNM_NOMATCH);
    CHECK_INT(fnmatch("/a/*", "/a/b/c", FNM_PATHNAME), FNM_NOMATCH);
    CHECK_INT(fnmatch("[]x]", "]", 0), 0);
}

/* ---- Dates ---------------------------------------------------------------------------------- */

TEST(dates) {
    for (int i = 0; i < 5000; i++) {
        time_t t = (time_t)(unit_random() % 8000000000ull) - 2000000000l;   /* 1906 to 2160 */
        struct tm tm;
        gmtime_r(&t, &tm);
        int want[8], got[8] = { tm.tm_sec, tm.tm_min, tm.tm_hour, tm.tm_mday, tm.tm_mon, tm.tm_year, tm.tm_wday, tm.tm_yday };
        host_gmtime(t, want);
        if (memcmp(got, want, sizeof(got)) != 0 || timegm(&tm) != t) CHECK_INT(timegm(&tm), t);
    }
    time_t leap = 951782400;                            /* 29 February 2000 */
    char out[64];
    strftime(out, sizeof(out), "%Y-%m-%d %H:%M:%S %a %b %j", gmtime(&leap));
    CHECK_TEXT(out, "2000-02-29 00:00:00 Tue Feb 060");
    struct tm over = { .tm_year = 125, .tm_mon = 12, .tm_mday = 32 };       /* mktime puts it right */
    mktime(&over);
    CHECK(over.tm_year == 126 && over.tm_mon == 1 && over.tm_mday == 1);
}

/* ---- Hashes and packing ------------------------------------------------------------------------ */

TEST(sha256) {
    uint8_t hash[SHA256_SIZE];
    char hex[2 * SHA256_SIZE + 1];
    sha256("abc", 3, hash);
    for (int i = 0; i < SHA256_SIZE; i++) snprintf(hex + 2 * i, 3, "%02x", hash[i]);
    CHECK_TEXT(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    static uint8_t many[1000];
    uint8_t pieces[SHA256_SIZE];
    struct sha256 s;
    sha256(many, sizeof(many), hash);
    sha256_init(&s);
    for (size_t at = 0, n = 1; at < sizeof(many); at += n, n = n * 2 + 1) {
        if (n > sizeof(many) - at) n = sizeof(many) - at;
        sha256_update(&s, many + at, n);
        if (at + n == sizeof(many)) break;
    }
    sha256_final(&s, pieces);
    CHECK(memcmp(hash, pieces, sizeof(hash)) == 0);
}

TEST(crypt) {
    /* From `openssl passwd -5 -salt saltstring`. */
    CHECK_TEXT(crypt("Hello world!", "$5$saltstring"), "$5$saltstring$5B8vYYiY.CVt1RlTTf8KbXBH3hsxY/GNooZaBBGWEc5");
    CHECK(crypt("x", "$1$old$") == NULL);
    CHECK(crypt_equal("abc", "abc") && !crypt_equal("abc", "abd") && !crypt_equal("abc", "ab"));
}

TEST(inflate) {
    /* zlib.compress(b"hello hello hello hello\n", 9), and level 0. */
    static const uint8_t packed[] = {
        0x78, 0xDA, 0xCB, 0x48, 0xCD, 0xC9, 0xC9, 0x57, 0xC8, 0x40, 0x27, 0xB9, 0x00, 0x70, 0xBE, 0x08, 0xBB };
    static const uint8_t stored[] = {
        0x78, 0x01, 0x01, 0x03, 0x00, 0xFC, 0xFF, 'a', 'b', 'c', 0x02, 0x4D, 0x01, 0x27 };
    uint8_t out[25] = { 0 };
    CHECK(zlib_unpack(packed, sizeof(packed), out, 24));
    CHECK_TEXT((char *)out, "hello hello hello hello\n");
    CHECK(!zlib_unpack(packed, sizeof(packed), out, 23));       /* not the size it was said to be */
    CHECK(!zlib_unpack(packed, 9, out, 24));                    /* cut short */
    CHECK(zlib_unpack(stored, sizeof(stored), out, 3) && memcmp(out, "abc", 3) == 0);
    for (int i = 0; i < 20000; i++) {                           /* damaged: it may fail, not crash */
        uint8_t bad[sizeof(packed)];
        memcpy(bad, packed, sizeof(bad));
        for (int n = 0; n < 3; n++) bad[2 + unit_random() % (sizeof(bad) - 2)] = (uint8_t)unit_random();
        zlib_unpack(bad, sizeof(bad), out, 24);
    }
}

/* ---- Undo and redo ------------------------------------------------------------- */

#define PAGE 400
static char page[PAGE + 1];                                     /* a text, and changes to it */

static bool edit(struct undo **u, int at, int out, const char *in, bool typed) {
    int n = (int)strlen(page), more = (int)strlen(in);
    bool noted = undo_note(u, at, page + at, out, in, more, at + out, at, typed);
    memmove(page + at + more, page + at + out, (size_t)(n - at - out + 1));
    memcpy(page + at, in, (size_t)more);
    return noted;
}

/* A whole step back, or (redo) again. False: there is none. */
static bool step(struct undo *u, bool redo) {
    struct undo_change c;
    do {
        if (!undo_take(u, redo, &c)) return false;
        int n = (int)strlen(page);
        CHECK(c.at + c.out_length <= n && memcmp(page + c.at, c.out, (size_t)c.out_length) == 0);
        memmove(page + c.at + c.in_length, page + c.at + c.out_length, (size_t)(n - c.at - c.out_length + 1));
        memcpy(page + c.at, c.in, (size_t)c.in_length);
    } while (c.more);
    return true;
}

static void type_in(struct undo **u, const char *text) {
    for (; *text; text++) edit(u, (int)strlen(page), 0, (char[]){ *text, '\0' }, true);
}

TEST(undo_words) {
    struct undo *u = NULL;
    page[0] = '\0';
    CHECK(!step(u, false) && !step(u, true));
    type_in(&u, "one two");
    CHECK(step(u, false));
    CHECK_TEXT(page, "one ");                                   /* a word is one step */
    type_in(&u, "six");                                         /* not one with the letters before the undo */
    CHECK(!step(u, true));
    CHECK(step(u, false));
    CHECK_TEXT(page, "one ");
    CHECK(step(u, true));
    CHECK_TEXT(page, "one six");
    edit(&u, 6, 1, "", true);                                   /* Backspace, twice: one step */
    edit(&u, 5, 1, "", true);
    CHECK_TEXT(page, "one s");
    CHECK(step(u, false));
    CHECK_TEXT(page, "one six");
    edit(&u, 0, 1, "", true);                                   /* and Delete */
    edit(&u, 0, 1, "", true);
    CHECK(step(u, false));
    CHECK_TEXT(page, "one six");
    edit(&u, 4, 3, "", false);
    type_in(&u, "x");
    edit(&u, 5, 0, "\xC3\xBC", true);                           /* one letter, of two bytes */
    CHECK(step(u, false));
    CHECK_TEXT(page, "one ");
    CHECK(!edit(&u, 0, 3, "one", false));                       /* that changes nothing */
    edit(&u, 0, 4, "", false);                                  /* moved: taken out, and put elsewhere */
    CHECK(edit(&u, 0, 0, " one", false));
    undo_link(u);
    CHECK(step(u, false));
    CHECK_TEXT(page, "one ");
    CHECK(step(u, true));
    CHECK_TEXT(page, " one");
    undo_free(&u);
    CHECK(u == NULL);
}

TEST(undo_random) {
    /* Any changes, all taken back and all made again, give the same texts. */
    for (int round = 0; round < 300; round++) {
        struct undo *u = NULL;
        char first[PAGE + 1], last[PAGE + 1];
        strcpy(page, "The text as it was.");
        strcpy(first, page);
        for (int i = 0; i < 60; i++) {
            int n = (int)strlen(page), at = (int)(unit_random() % (unsigned)(n + 1));
            int most = n - at < 5 ? n - at : 5, out = (int)(unit_random() % (unsigned)(most + 1));
            char in[6] = "";
            for (size_t k = unit_random() % 6; k > 0; k--) in[k - 1] = "ab c\n"[unit_random() % 5];
            in[5] = '\0';
            bool noted = edit(&u, at, out, n > PAGE - 10 ? "" : in, unit_random() % 2);
            if (noted && unit_random() % 5 == 0) undo_link(u);
            if (unit_random() % 6 == 0) step(u, unit_random() % 2);
        }
        while (step(u, true)) { }
        strcpy(last, page);
        while (step(u, false)) { }
        CHECK_TEXT(page, first);
        while (step(u, true)) { }
        CHECK_TEXT(page, last);
        undo_free(&u);
    }
}

TEST(undo_limits) {
    /* The oldest go when there are too many, or they are too large. */
    struct undo *u = NULL;
    page[0] = '\0';
    for (int i = 0; i < 2500; i++) edit(&u, 0, i % 2, i % 2 ? "" : "x", false);
    int steps = 0;
    while (step(u, false)) steps++;
    CHECK_INT(steps, 1000);
    undo_free(&u);
    int size = 4 << 20;
    char *large = malloc((size_t)size);
    memset(large, 'x', (size_t)size);
    for (int i = 0; i < 6; i++) CHECK(undo_note(&u, 0, large, i % 2 ? size : 0, large, i % 2 ? 0 : size, 0, 0, false));
    struct undo_change c;
    for (steps = 0; undo_take(u, false, &c); ) steps++;
    CHECK_INT(steps, 4);
    undo_free(&u);
    free(large);
}

/* ---- log.h: the lines of the files that logd keeps ------------------------------- */

TEST(log_lines) {
    struct log_entry e = { .ms = 1798471034007, .level = LOG_WARNING, .pid = 12, .uid = 1000, .program = "httpd",
                           .text = "a - 5 % line: \xC3\xA4" }, back;
    char line[LOG_LINE_MAX];
    log_format(&e, line, sizeof(line));
    CHECK_TEXT(line, "2026-12-28 15:17:14.007 warning httpd 12 1000 - a - 5 % line: \xC3\xA4\n");
    CHECK(log_parse(line, &back));
    CHECK(back.ms == e.ms);
    CHECK_INT(back.level, LOG_WARNING);
    CHECK_INT(back.pid, 12);
    CHECK_INT(back.uid, 1000);
    CHECK_TEXT(back.program, "httpd");
    CHECK_TEXT(back.topic, "");
    CHECK_TEXT(back.text, e.text);
    strcpy(e.topic, "disk");
    memset(e.text, 'x', LOG_TEXT_MAX);                  /* the longest */
    strcpy(e.program, "fifteen_letters");
    CHECK(log_format(&e, line, sizeof(line)) < (int)sizeof(line));
    CHECK(log_parse(line, &back));
    CHECK_TEXT(back.topic, "disk");
    CHECK_TEXT(back.text, e.text);
    CHECK(!log_parse("", &back));
    CHECK(!log_parse("2026-12-28 15:17:14.007 loud httpd 12 1000 - text", &back));
    CHECK(!log_parse("2026-13-28 15:17:14.007 info httpd 12 1000 - text", &back));
    CHECK(!log_parse("half a li", &back));
    log_file_for(&e, line, sizeof(line));
    CHECK_TEXT(line, "/var/log/user-1000.log");
    e.uid = 65534;
    log_file_for(&e, line, sizeof(line));
    CHECK_TEXT(line, LOG_SYSTEM);
    e.flags = LOG_PRIVATE;
    log_file_for(&e, line, sizeof(line));
    CHECK_TEXT(line, LOG_HIDDEN);
}

/* ---- /etc/services ---------------------------------------------------------------- */

static struct service_list services;
static int complaints;

static void count_complaint(const char *name, const char *what) {
    (void)name;
    (void)what;
    complaints++;
}

/* Read these lines, all of them good, and work out the order. */
static void read_list(const char *const *lines, int count) {
    services.count = complaints = 0;
    for (int i = 0; i < count; i++) CHECK_TEXT(service_list_add(&services, lines[i]), NULL);
    CHECK_INT(services.count, count);
    service_list_order(&services, count_complaint);
}

TEST(service_lines) {
    services.count = 0;
    CHECK_TEXT(service_list_add(&services, "# a comment\n"), NULL);
    CHECK_TEXT(service_list_add(&services, "  \t\n"), NULL);
    CHECK_TEXT(service_list_add(&services, ""), NULL);
    CHECK_INT(services.count, 0);
    /* As before there were options, also without spaces around the = */
    CHECK_TEXT(service_list_add(&services, "httpd = manual /bin/httpd -p 80 a=b\n"), NULL);
    CHECK_TEXT(service_list_add(&services, "x=boot /bin/x=y"), NULL);
    CHECK_INT(services.count, 2);
    CHECK_TEXT(services.lines[0].name, "httpd");
    CHECK_TEXT(services.lines[0].command, "/bin/httpd -p 80 a=b");
    CHECK_INT(services.lines[0].when, WHEN_MANUAL);
    CHECK_INT(services.lines[0].ready, READY_START);
    CHECK_INT(services.lines[0].within, 15);
    CHECK_TEXT(services.lines[1].command, "/bin/x=y");
    CHECK_TEXT(service_list_add(&services, "job = desktop needs=x needs=httpd after=x ready=end within=60 /bin/job\n"), NULL);
    CHECK_TEXT(services.lines[2].needs_names, "x,httpd");
    CHECK_TEXT(services.lines[2].after_names, "x");
    CHECK_INT(services.lines[2].ready, READY_END);
    CHECK_INT(services.lines[2].within, 60);
    CHECK_TEXT(services.lines[2].command, "/bin/job");

    static const char *const bad[] = {
        "a", "a =", "a = boot", "a = boot needs=x", "a = sometimes /bin/a", "= boot /bin/a", "a,b = boot /bin/a",
        "a = boot ready=soon /bin/a", "a = boot within=0 /bin/a", "a = boot within=5s /bin/a", "a = boot needs= /bin/a",
        "a = boot color=red /bin/a", "httpd = boot /bin/again", "a_name_that_is_longer_than_31_bytes = boot /bin/a",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        if (service_list_add(&services, bad[i]) == NULL) CHECK_TEXT(bad[i], "refused");
    }
    char line[400] = "a = boot /bin/a ";
    memset(line + strlen(line), 'x', 150);
    CHECK(service_list_add(&services, line) != NULL);
    memcpy(line, "a = boot needs=", 15);
    CHECK(service_list_add(&services, line) != NULL);
    CHECK_INT(services.count, 3);
    for (int i = 3; i < MAX_SERVICES; i++) {
        snprintf(line, sizeof(line), "s%d = boot /bin/a", i);
        CHECK_TEXT(service_list_add(&services, line), NULL);
    }
    CHECK(service_list_add(&services, "more = boot /bin/a") != NULL);
}

TEST(service_order) {
    static const char *const lines[] = {
        "web = boot needs=net after=log /bin/a", "net = manual needs=setup /bin/a",
        "setup = manual ready=end /bin/a",       "log = boot after=setup /bin/a",
        "alone = boot /bin/a",
    };
    read_list(lines, 5);
    CHECK_INT(complaints, 0);
    CHECK_INT(services.lines[0].needs, 1 << 1);
    CHECK_INT(services.lines[0].needs_all, 1 << 1 | 1 << 2);
    CHECK_INT(services.lines[0].before, 1 << 1 | 1 << 2 | 1 << 3);
    CHECK_INT(services.lines[3].needs_all, 0);
    CHECK_INT(services.lines[3].before, 1 << 2);
    CHECK_INT(services.lines[4].before, 0);
}

TEST(service_circles) {
    /* a, b and c need each other; d needs one of them; e is fine */
    static const char *const needs[] = {
        "a = boot needs=b /bin/a", "b = boot needs=c /bin/a", "c = boot needs=a /bin/a",
        "d = boot needs=a /bin/a", "e = boot /bin/a",         "f = boot needs=f /bin/a",
        "g = boot needs=nosuch,e /bin/a",
    };
    read_list(needs, 7);
    CHECK_INT(complaints, 5);
    for (int i = 0; i < 7; i++) CHECK_INT(services.lines[i].broken, i != 3 && i != 4);
    CHECK(services.lines[3].needs_all & 1);

    /* With after=, only what would close the circle goes: all of them start. */
    static const char *const after[] = {
        "a = boot after=b,nosuch /bin/a", "b = boot after=c /bin/a", "c = boot after=a /bin/a", "d = boot needs=e /bin/a",
        "e = boot after=d /bin/a",
    };
    read_list(after, 5);
    CHECK_INT(complaints, 3);
    CHECK_INT(services.lines[0].after, 1 << 1);
    CHECK_INT(services.lines[1].after, 1 << 2);
    CHECK_INT(services.lines[2].after, 0);
    CHECK_INT(services.lines[4].after, 0);
    for (int i = 0; i < 5; i++) CHECK(!services.lines[i].broken);
}

/* Whatever the lines say, nothing that can start comes before itself: init would wait for ever. */
TEST(service_order_random) {
    for (int round = 0; round < 2000; round++) {
        services.count = 0;
        for (int i = 0; i < MAX_SERVICES; i++) {
            char line[128];
            snprintf(line, sizeof(line), "s%d = boot needs=s%d after=s%d,s%d /bin/a", i,
                     unit_random() % 3 ? (int)(unit_random() % (unsigned)(i + 1)) : (int)(unit_random() % MAX_SERVICES),
                     (int)(unit_random() % MAX_SERVICES), (int)(unit_random() % MAX_SERVICES));
            if (unit_random() % 2) snprintf(line, sizeof(line), "s%d = boot after=s%d /bin/a", i, (int)(unit_random() % MAX_SERVICES));
            service_list_add(&services, line);
        }
        service_list_order(&services, count_complaint);
        for (int i = 0; i < services.count; i++) {
            const struct service_line *s = &services.lines[i];
            if (!s->broken) CHECK(!(s->before & 1u << i));
            CHECK((s->before & (s->needs_all | s->after)) == (s->needs_all | s->after));
        }
    }
}
