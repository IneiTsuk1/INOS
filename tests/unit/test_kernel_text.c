/* The kernel's paths, wildcards, shell variables, strings and kprintf. */
#include "unit.h"
#include "kernel_stubs.h"
#include "match.h"
#include "path.h"
#include "klog.h"
#include "print.h"
#include "string.h"
#include "vars.h"

static const char *resolve(const char *cwd, const char *input) {
    static char out[PATH_MAX];
    return path_resolve(cwd, input, out) ? out : NULL;
}

TEST(paths) {
    CHECK_TEXT(resolve("/home", "a.txt"), "/home/a.txt");
    CHECK_TEXT(resolve("/home", "/a.txt"), "/a.txt");
    CHECK_TEXT(resolve("/", "a"), "/a");
    CHECK_TEXT(resolve("/home", ""), "/home");
    CHECK_TEXT(resolve("/home", "."), "/home");
    CHECK_TEXT(resolve("/home", ".."), "/");
    CHECK_TEXT(resolve("/", "../../.."), "/");
    CHECK_TEXT(resolve("/a/b", "../c/./d//e/"), "/a/c/d/e");
    CHECK_TEXT(resolve("/a", "..."), "/a/...");
    CHECK_TEXT(resolve("/a", ".x/..y"), "/a/.x/..y");
    CHECK_TEXT(resolve("/a", "~"), HOME_DIR);
    CHECK_TEXT(resolve("/a", "~/x"), HOME_DIR "/x");
    CHECK_TEXT(resolve("/a", "~x"), "/a/~x");
}

TEST(long_paths) {
    /* The longest that fits is PATH_MAX - 1 characters; one more does not. */
    char input[PATH_MAX * 3];
    memset(input, 'x', sizeof(input));
    input[0] = '/';
    input[PATH_MAX - 1] = '\0';
    CHECK_TEXT(resolve("/", input), input);
    input[PATH_MAX - 1] = 'x';
    input[PATH_MAX] = '\0';
    CHECK(resolve("/", input) == NULL);
    input[PATH_MAX] = 'x';
    input[sizeof(input) - 1] = '\0';
    CHECK(resolve("/", input) == NULL);
}

TEST(wildcards) {
    CHECK(wildcard_match("file-*.txt", "file-001.txt"));
    CHECK(!wildcard_match("file-*.txt", "file-001.md"));
    CHECK(wildcard_match("*", ""));
    CHECK(wildcard_match("", ""));
    CHECK(!wildcard_match("", "a"));
    CHECK(!wildcard_match("?", ""));
    CHECK(wildcard_match("a*b*c", "aXbYbZc"));      /* the first b is not the one */
    CHECK(!wildcard_match("a*b*c", "aXbYbZ"));
    CHECK(wildcard_match("**x**", "x"));
    CHECK(has_wildcards("a?"));
    CHECK(!has_wildcards("a.b"));
}

static int seen;
static void see(const char *name, const char *value, bool exported) {
    (void)name; (void)value; (void)exported;
    seen++;
}

TEST(variables) {
    CHECK(var_set("HOME", "/home", true));
    CHECK_TEXT(var_get("HOME", 4), "/home");
    CHECK_TEXT(var_get("HOMER", 4), "/home");       /* only the first 4 */
    CHECK(var_get("HOM", 3) == NULL);
    CHECK(!var_set("1A", "x", false));
    CHECK(!var_set("", "x", false));
    char value[VAR_VALUE_MAX + 1];
    memset(value, 'v', sizeof(value));
    value[VAR_VALUE_MAX] = '\0';
    CHECK(!var_set("LONG", value, false));
    value[VAR_VALUE_MAX - 1] = '\0';
    CHECK(var_set("LONG", value, false));
    CHECK(var_unset("LONG"));
    CHECK(!var_unset("LONG"));
    char name[] = "V00";
    int made = 0;
    for (int i = 0; i < 99; i++) {                  /* until the table is full */
        name[1] = (char)('0' + i / 10);
        name[2] = (char)('0' + i % 10);
        made += var_set(name, "x", false);
    }
    CHECK_INT(made, MAX_VARS - 1);
    var_each(see);
    CHECK_INT(seen, MAX_VARS);
}

TEST(kernel_memory_functions) {
    /* Every length and alignment around the 8-byte steps. */
    static uint8_t a[80], b[80];
    bool right = true;
    for (size_t to = 0; to < 9; to++) {
        for (size_t from = 0; from < 9; from++) {
            for (size_t n = 0; n < 40; n++) {
                for (size_t i = 0; i < sizeof(a); i++) a[i] = b[i] = (uint8_t)(i * 7);
                memmove(a + to, a + from, n);       /* they overlap */
                for (size_t i = 0; i < sizeof(a); i++) {
                    uint8_t want = i >= to && i < to + n ? b[i - to + from] : b[i];
                    right &= a[i] == want;
                }
                memset(a + to, 0xAB, n);
                right &= (to == 0 || a[to - 1] != 0xAB) && a[to + n] != 0xAB;
            }
        }
    }
    CHECK(right);
}

static const char *print(const char *format, ...) {
    va_list args;
    stub_forget_printed();
    va_start(args, format);
    kvprintf(format, args);
    va_end(args);
    return stub_printed;
}

TEST(kprintf) {
    CHECK_TEXT(print("%s|%c|%%", "text", 'x'), "text|x|%");
    CHECK_TEXT(print("%s", (char *)NULL), "(null)");
    CHECK_TEXT(print("%d %d", -5, 2147483647), "-5 2147483647");
    CHECK_TEXT(print("%d", -2147483647 - 1), "-2147483648");
    CHECK_TEXT(print("%ld", INT64_MIN), "-9223372036854775808");
    CHECK_TEXT(print("%lu", UINT64_MAX), "18446744073709551615");
    CHECK_TEXT(print("%5d|%05u|%016lx", 42, 42u, 0xBEEFul), "   42|00042|000000000000beef");
    CHECK_TEXT(print("%p", (void *)0x1000), "0x0000000000001000");
    CHECK_TEXT(print("%"), "");
    CHECK_TEXT(print("%q"), "%q");
}

static char tail[4096];
static size_t tail_length;

static void put_tail(char c) {
    if (tail_length + 1 < sizeof(tail)) tail[tail_length++] = c;
    tail[tail_length] = '\0';
}

static const char *log_tail(int lines, size_t width) {
    tail_length = 0;
    tail[0] = '\0';
    klog_tail(lines, width, put_tail);
    return tail;
}

TEST(kernel_log) {
    kprintf("one\ntwo\nthree\n\n");
    CHECK_TEXT(log_tail(2, 80), "two\nthree\n");
    CHECK_TEXT(log_tail(1, 3), "thr\n");
    CHECK_TEXT(log_tail(0, 80), "");
    kprintf("\x1b[K\rno end");
    CHECK_TEXT(log_tail(1, 80), "[Kno end\n");
    /* More than it holds: the oldest is gone, and the first line may be cut. */
    for (int i = 0; i < KLOG_SIZE; i++) kprintf("%d\n", i % 10);
    CHECK_TEXT(log_tail(3, 80), "1\n2\n3\n");
    log_tail(1000000, 80);
    CHECK_INT(tail_length, sizeof(tail) - 1);
}

TEST(captured_output) {
    struct captured out = { 0 }, errors = { 0 };
    struct print_capture capture = { .output = &out, .errors = &errors };
    stub_forget_printed();
    print_capture_start(&capture);
    CHECK(print_capturing());
    for (int i = 0; i < 100; i++) kprintf("line %d\n", i);
    kprintf_error("wrong\n");
    /* One inside the other: the inner one catches the output only. */
    struct captured inner_out = { 0 };
    struct print_capture inner = { .output = &inner_out };
    print_capture_start(&inner);
    kprintf("inside\n");
    kprintf_error("still wrong\n");
    print_capture_stop(&inner);
    CHECK(print_capturing());
    struct captured taken = print_capture_take(&inner);
    CHECK_TEXT(taken.data, "inside\n");
    CHECK(inner_out.data == NULL && inner_out.length == 0);
    print_capture_stop(&capture);
    CHECK(!print_capturing());
    kprintf("shown");
    CHECK_INT(out.length, 10 * 7 + 90 * 8);
    CHECK_TEXT(errors.data, "wrong\nstill wrong\n");
    CHECK_TEXT(stub_printed, "shown");
    host_free(taken.data);
    host_free(out.data);
    host_free(errors.data);
}
