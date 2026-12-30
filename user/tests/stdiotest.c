/* stdiotest: the C library's newer half: printf's floating point, strtod,
   sscanf, the maths functions, buffered FILEs, setjmp/longjmp, time and
   strftime, atexit. Prints what fails; exits with the number of failures. */
#include "libc.h"

static int failures, checks;

static void same(const char *got, const char *want, const char *what) {
    checks++;
    if (strcmp(got, want) != 0) {
        printf("  %s: got \"%s\", want \"%s\"  FAILED\n", what, got, want);
        failures++;
    }
}

static void check(bool ok, const char *what) {
    checks++;
    if (!ok) {
        printf("  %s  FAILED\n", what);
        failures++;
    }
}

/* Close enough: within a few units in the last place. */
static bool near(double got, double want) {
    if (got == want) return true;
    double d = fabs(got - want), scale = fabs(want) > 1e-300 ? fabs(want) : 1e-300;
    return d / scale < 4e-16;
}

static void test_printf_float(void) {
    char b[256];
    #define F(fmt, v, want) snprintf(b, sizeof(b), fmt, v); same(b, want, fmt " of " #v)
    F("%f", 3.14159265358979, "3.141593");
    F("%.2f", 2.675, "2.67");                  /* 2.675 is 2.67499999... */
    F("%.0f", 0.5, "0");                        /* ties to even */
    F("%.0f", 1.5, "2");
    F("%.0f", 2.5, "2");
    F("%.3f", -0.0005, "-0.001");
    F("%.3f", 0.0004, "0.000");
    F("%10.3f", -3.5, "    -3.500");
    F("%-10.1f|", 2.25, "2.2       |");
    F("%+08.2f", 3.14159, "+0003.14");
    F("%f", 1e20, "100000000000000000000.000000");
    F("%.20f", 0.1, "0.10000000000000000555");
    F("%e", 12345.678, "1.234568e+04");
    F("%.0e", 5e-324, "5e-324");
    F("%E", 1e-10, "1.000000E-10");
    F("%g", 100000.0, "100000");
    F("%g", 1000000.0, "1e+06");
    F("%g", 0.0001, "0.0001");
    F("%g", 0.00001, "1e-05");
    F("%g", 0.1 + 0.2, "0.3");
    F("%.17g", 0.1 + 0.2, "0.30000000000000004");
    F("%.14g", 3.0, "3");
    F("%#g", 3.0, "3.00000");
    F("%g", 0.0, "0");
    F("%g", -0.0, "-0");
    F("%f", 1.0 / 0.0, "inf");
    F("%5.1f", -1.0 / 0.0, " -inf");
    F("%F", 0.0 / 0.0, "NAN");
    F("%a", 1.0, "0x1p+0");
    F("%a", 0.5, "0x1p-1");
    F("%a", 255.0, "0x1.fep+7");
    F("%.1a", 1.96875, "0x2.0p+0");
    F("%A", -3.0, "-0X1.8P+1");
    F("%.3f", 999.9996, "1000.000");
    F("%.1e", 9.96, "1.0e+01");
    F("%.15g", 1.7976931348623157e308, "1.79769313486232e+308");
    F("%Lf", (long double)2.5, "2.500000");
    snprintf(b, sizeof(b), "%#x %#o %#X", 255, 8, 0);
    same(b, "0xff 010 0", "%#x %#o");
    snprintf(b, sizeof(b), "%5.2s|%c|%%|%n", "hello", 'z', &(int){0});
    same(b, "   he|z|%|", "mixed");
    char *heap;
    int n = asprintf(&heap, "%s-%d-%.1f", "x", 7, 0.25);
    same(heap, "x-7-0.2", "asprintf");
    check(n == 7, "asprintf's length");
    free(heap);
}

static void test_strtod(void) {
    char *end;
    check(strtod("0.1", NULL) == 0.1, "strtod 0.1");
    check(strtod("  -12.5e3xyz", &end) == -12500 && strcmp(end, "xyz") == 0, "strtod with an exponent and a tail");
    check(strtod("1e400", NULL) == __builtin_inf(), "strtod overflows to inf");
    check(strtod("1e-400", NULL) == 0, "and underflows to 0");
    check(strtod("4.9406564584124654e-324", NULL) == 0x1p-1074, "the smallest subnormal");
    check(strtod("2.2250738585072011e-308", NULL) == 0x0.fffffffffffffp-1022, "the largest subnormal");
    check(strtod("1.7976931348623157e308", NULL) == 1.7976931348623157e308, "the largest double");
    check(strtod("0x1.8p3", NULL) == 12.0, "hex 0x1.8p3");
    check(strtod("0x10", NULL) == 16.0, "hex 0x10");
    check(isinf(strtod("-Infinity", NULL)) && strtod("-inf", NULL) < 0, "inf");
    check(isnan(strtod("nan", NULL)), "nan");
    check(strtod("abc", &end) == 0 && strcmp(end, "abc") == 0, "no number: end is the start");
    check(strtod("9007199254740993", NULL) == 9007199254740992.0, "2^53 + 1 rounds to even");
    check(strtod("9007199254740993.0000000001", NULL) == 9007199254740994.0, "just above halfway rounds up");
    check(strtod("123456789012345678901234567890", NULL) == 1.2345678901234568e29, "30 digits");
    /* Round trips of random doubles through %.17g. */
    int bad = 0;
    uint64_t state = 0x123456789ABCDEFull;
    char b[64];
    for (int i = 0; i < 3000; i++) {
        state ^= state << 13, state ^= state >> 7, state ^= state << 17;
        uint64_t bits = state & 0x7FEFFFFFFFFFFFFFull;      /* finite */
        double x;
        memcpy(&x, &bits, sizeof(x));
        snprintf(b, sizeof(b), "%.17g", x);
        double y = strtod(b, NULL);
        if (memcmp(&x, &y, sizeof(x)) != 0) {
            if (bad++ < 3) printf("  round trip of %s failed\n", b);
        }
    }
    check(bad == 0, "3000 random doubles survive %.17g and strtod");
    check(atof("2.5") == 2.5, "atof");
}

static void test_scanf(void) {
    int a = 0, b = 0, n = 0;
    char word[16] = "", rest[16] = "";
    double d = 0;
    float f = 0;
    unsigned x = 0;
    int got = sscanf("  42 -7 hello 3.25 0x1f tail", "%d %d %15s %lf %x %n", &a, &b, word, &d, &x, &n);
    check(got == 5 && a == 42 && b == -7 && strcmp(word, "hello") == 0 && d == 3.25 && x == 31 && n == 24,
          "sscanf %d %d %s %lf %x %n");
    got = sscanf("key=value;", "%15[^=]=%15[^;]", word, rest);
    check(got == 2 && strcmp(word, "key") == 0 && strcmp(rest, "value") == 0, "sscanf %[^=]");
    got = sscanf("abc-1x", "%[a-c]%[-0-9]", word, rest);
    check(got == 2 && strcmp(word, "abc") == 0 && strcmp(rest, "-1") == 0, "sscanf %[a-c]");
    got = sscanf("12abc", "%d%3s", &a, word);
    check(got == 2 && a == 12 && strcmp(word, "abc") == 0, "sscanf gives back what %d did not use");
    got = sscanf("1.5e2", "%f", &f);
    check(got == 1 && f == 150.0f, "sscanf %f");
    check(sscanf("", "%d", &a) == EOF, "sscanf of nothing: EOF");
    check(sscanf("x", "%d", &a) == 0, "sscanf of no number: 0");
    char c1, c2;
    check(sscanf("ab", "%c%c", &c1, &c2) == 2 && c1 == 'a' && c2 == 'b', "sscanf %c");
}

static void test_math(void) {
    check(sqrt(2) == 1.4142135623730951, "sqrt");
    check(floor(-2.5) == -3 && ceil(-2.5) == -2 && trunc(-2.5) == -2 && round(-2.5) == -3, "floor ceil trunc round");
    check(signbit(floor(-0.0)) && signbit(ceil(-0.5)), "they keep -0");
    check(rint(2.5) == 2 && rint(3.5) == 4, "rint: ties to even");
    check(fmod(10, 3) == 1 && fmod(-10, 3) == -1 && fmod(5.5, 1) == 0.5, "fmod");
    check(near(exp(1), M_E) && exp(0) == 1, "exp");
    check(near(log(M_E), 1) && log(1) == 0 && log2(1024) == 10 && log10(1000) == 3, "log, log2, log10");
    check(pow(2, 10) == 1024 && pow(10, 15) == 1e15 && pow(2, -2) == 0.25 && pow(-2, 3) == -8, "pow, whole powers");
    check(near(pow(2, 0.5), sqrt(2)) && isnan(pow(-2, 0.5)) && pow(0, 0) == 1 && pow(1, NAN) == 1, "pow, other cases");
    check(near(sin(M_PI / 6), 0.5) && near(cos(M_PI / 3), 0.5) && near(tan(M_PI / 4), 1), "sin cos tan");
    check(near(atan2(1, 1), M_PI_4) && near(atan2(-1, -1), -3 * M_PI_4) && near(asin(1), M_PI_2) && near(acos(-1), M_PI),
          "atan2 asin acos");
    check(near(sinh(1), 1.1752011936438014) && near(cosh(1), 1.5430806348152437) && near(tanh(0.5), 0.46211715726000974),
          "sinh cosh tanh");
    check(near(expm1(1e-10), 1.00000000005e-10) && near(log1p(1e-10), 9.9999999995e-11), "expm1 and log1p keep small values");
    int e;
    double m = frexp(48, &e);
    check(m == 0.75 && e == 6 && ldexp(0.75, 6) == 48 && ldexp(1, -1074) == 0x1p-1074, "frexp, ldexp");
    double whole;
    check(modf(-3.25, &whole) == -0.25 && whole == -3, "modf");
    check(hypot(3, 4) == 5 && cbrt(27) == 3 && cbrt(-8) == -2, "hypot, cbrt");
    check(isinf(HUGE_VAL) && isnan(NAN) && fpclassify(1e-310) == FP_SUBNORMAL, "classes");
}

static void test_files(void) {
    const char *path = "/tmp/stdiotest.txt";
    FILE *f = fopen(path, "w");
    check(f != NULL, "fopen for writing");
    if (f == NULL) return;
    for (int i = 0; i < 1000; i++) fprintf(f, "line %d %.1f\n", i, i / 2.0);
    fputs("last", f);
    check(fclose(f) == 0, "fclose writes it out");

    f = fopen(path, "r");
    check(f != NULL, "fopen for reading");
    if (f == NULL) return;
    char line[64];
    int lines = 0;
    bool right = true;
    while (fgets(line, sizeof(line), f)) {
        char want[64];
        if (lines < 1000) snprintf(want, sizeof(want), "line %d %.1f\n", lines, lines / 2.0);
        else strcpy(want, "last");
        if (strcmp(line, want) != 0) right = false;
        lines++;
    }
    check(lines == 1001 && right, "fgets reads every line back");
    check(feof(f) && !ferror(f), "feof at the end");
    rewind(f);
    check(fgetc(f) == 'l' && ungetc('X', f) == 'X' && fgetc(f) == 'X' && fgetc(f) == 'i', "fgetc and ungetc");
    check(ftell(f) == 2, "ftell counts what was read");
    check(fseek(f, -4, SEEK_END) == 0 && fgets(line, sizeof(line), f) && strcmp(line, "last") == 0, "fseek from the end");
    fseek(f, 0, SEEK_SET);
    int number;
    double half;
    check(fscanf(f, "line %d %lf", &number, &half) == 2 && number == 0 && half == 0, "fscanf");
    char *text = NULL;
    size_t size = 0;
    check(getline(&text, &size, f) == 1 && strcmp(text, "\n") == 0, "getline");
    check(getline(&text, &size, f) == 11 && strcmp(text, "line 1 0.5\n") == 0, "getline again");
    free(text);
    fclose(f);

    /* Reading and writing one stream: "r+". */
    f = fopen(path, "r+");
    check(f != NULL && fgets(line, sizeof(line), f) && fputs("LINE", f) >= 0, "r+: read, then write");
    fflush(f);
    fseek(f, 0, SEEK_SET);
    fgets(line, sizeof(line), f);
    fgets(line, sizeof(line), f);
    check(strcmp(line, "LINE 1 0.5\n") == 0, "the write went where the read stopped");
    fclose(f);

    f = fopen(path, "a");
    fputs("\nappended", f);
    fclose(f);
    f = fopen(path, "r");
    fseek(f, -8, SEEK_END);
    check(fread(line, 1, 8, f) == 8 && memcmp(line, "appended", 8) == 0, "\"a\" appends");
    fclose(f);
    check(remove(path) == 0 && fopen(path, "r") == NULL && errno == ENOENT, "remove; fopen of a missing file: ENOENT");

    FILE *t = tmpfile();
    check(t != NULL, "tmpfile");
    if (t) {
        fwrite("temporary", 1, 9, t);
        rewind(t);
        char got[16] = "";
        check(fread(got, 1, 16, t) == 9 && memcmp(got, "temporary", 9) == 0, "and it reads back");
        fclose(t);
    }

    /* A big fwrite and fread go past the buffer. */
    f = fopen(path, "w+");
    static char big[20000], back[20000];
    for (size_t i = 0; i < sizeof(big); i++) big[i] = (char)(i * 7);
    check(fwrite(big, 1, sizeof(big), f) == sizeof(big), "a 20000-byte fwrite");
    rewind(f);
    check(fread(back, 1, sizeof(back), f) == sizeof(back) && memcmp(big, back, sizeof(big)) == 0, "and fread");
    fclose(f);
    remove(path);

    /* setvbuf: a line-buffered stream writes at each newline. */
    int fds[2];
    pipe(fds);
    FILE *w = fdopen(fds[1], "w");
    setvbuf(w, NULL, _IOLBF, 0);
    fputs("partial", w);
    struct pollfd p = { fds[0], POLLIN, 0 };
    check(poll(&p, 1, 0) == 0, "line buffered: nothing yet");
    fputs(" line\n", w);
    char got[32] = "";
    check(poll(&p, 1, 0) == 1 && read(fds[0], got, sizeof(got)) == 13, "the newline writes it");
    fclose(w);
    close(fds[0]);
}

static jmp_buf jump;
static int depth;

static void dive(int n) {
    depth = n;
    if (n == 50) longjmp(jump, 7);
    dive(n + 1);
}

static void test_setjmp(void) {
    volatile int passes = 0;
    int r = setjmp(jump);
    passes++;
    if (r == 0) dive(0);
    check(r == 7 && passes == 2 && depth == 50, "longjmp out of 50 calls");
    r = setjmp(jump);
    if (r == 0) longjmp(jump, 0);
    check(r == 1, "longjmp(env, 0) returns 1");
    sigjmp_buf sj;
    sigset_t usr1 = 1ull << (SIGUSR1 - 1), now;
    if (sigsetjmp(sj, 1) == 0) {
        sigprocmask(SIG_BLOCK, &usr1, NULL);
        siglongjmp(sj, 1);
    }
    sigprocmask(SIG_BLOCK, NULL, &now);
    check(!(now & usr1), "siglongjmp puts the signal mask back");
}

static void test_time(void) {
    time_t t = 951782400;                       /* 2000-02-29 00:00:00 */
    struct tm tm;
    gmtime_r(&t, &tm);
    check(tm.tm_year == 100 && tm.tm_mon == 1 && tm.tm_mday == 29 && tm.tm_wday == 2 && tm.tm_yday == 59, "gmtime");
    char b[128];
    strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S %a %b %j %u %V %G", &tm);
    same(b, "2000-02-29 00:00:00 Tue Feb 060 2 09 2000", "strftime");
    tm.tm_mday += 1;                            /* March 1st */
    tm.tm_hour = 25;                            /* and a day more */
    check(mktime(&tm) == t + 2 * 86400 + 3600 && tm.tm_mon == 2 && tm.tm_mday == 2 && tm.tm_hour == 1,
          "mktime carries over and fills in");
    time_t negative = -1;
    gmtime_r(&negative, &tm);
    check(tm.tm_year == 69 && tm.tm_mon == 11 && tm.tm_mday == 31 && tm.tm_sec == 59, "before 1970");
    check(time(NULL) > 1700000000, "time");
    clock_t c0 = clock();
    volatile double x = 0;
    for (int i = 0; i < 200000; i++) x += i;
    check(clock() >= c0, "clock");
    check(strcmp(setlocale(LC_ALL, ""), "C") == 0 && localeconv()->decimal_point[0] == '.', "locale C");
}

/* popen and system go through /bin/sh. */
static void test_programs(void) {
    FILE *p = popen("echo one; echo two", "r");
    check(p != NULL, "popen for reading");
    if (p) {
        char a[16] = "", b[16] = "";
        check(fgets(a, sizeof(a), p) && fgets(b, sizeof(b), p) && strcmp(a, "one\n") == 0 &&
              strcmp(b, "two\n") == 0, "reads the command's output");
        int status = pclose(p);
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "pclose gives its status");
    }
    p = popen("cat > /tmp/stdiotest-popen.txt", "w");
    check(p != NULL, "popen for writing");
    if (p) {
        fprintf(p, "through a pipe %d\n", 42);
        pclose(p);
        FILE *f = fopen("/tmp/stdiotest-popen.txt", "r");
        char line[64] = "";
        check(f && fgets(line, sizeof(line), f) && strcmp(line, "through a pipe 42\n") == 0, "and the command got it");
        if (f) fclose(f);
        remove("/tmp/stdiotest-popen.txt");
    }
    int status = system("exit 3");
    check(WIFEXITED(status) && WEXITSTATUS(status) == 3, "system gives the exit status");
    check(system(NULL) != 0, "system(NULL): there is a shell");
}

static void at_exit_one(void) { printf("stdiotest: atexit ran\n"); }

int main(void) {
    printf("stdiotest: floating-point printf, strtod, scanf, maths, FILEs, setjmp, time, popen\n");
    test_printf_float();
    test_strtod();
    test_scanf();
    test_math();
    test_files();
    test_setjmp();
    test_time();
    test_programs();
    printf("stdiotest: %d checks, %d failure%s\n", checks, failures, failures == 1 ? "" : "s");
    atexit(at_exit_one);
    /* Buffered output that only exit() writes out. */
    setvbuf(stdout, NULL, _IOFBF, 0);
    printf("stdiotest: exit flushed this\n");
    return failures;
}
