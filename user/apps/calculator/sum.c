#include "sum.h"
#include "libc.h"
#include "math.h"

/* sum:     product { + or - product }
   product: sign { * or / sign, or nothing at all, as in 2(3+4) }
   sign:    { + or - } power
   power:   after [ ^ sign ]
   after:   value { % or ! }
   value:   number, name, name value, ( sum ) */

struct reader {
    const char *at;
    double before;
    int degrees;
    const char *problem;                /* the first one */
};

#define PI 3.14159265358979323846

static double read_sum(struct reader *r);
static double read_sign(struct reader *r);

static double wrong(struct reader *r, const char *what) {
    if (r->problem == NULL) r->problem = what;
    return 0;
}

/* Is this next? Then go past it. */
static bool take(struct reader *r, const char *what) {
    while (*r->at == ' ') r->at++;
    size_t n = strlen(what);
    if (strncmp(r->at, what, n) != 0) return false;
    r->at += n;
    return true;
}

static double angle(const struct reader *r, double x)    { return r->degrees ? x * PI / 180 : x; }
static double as_angle(const struct reader *r, double x) { return r->degrees ? x * 180 / PI : x; }

/* sin(pi) must be 0, and not 1.2e-16. */
static double tidy(double x) { return fabs(x) < 1e-15 ? 0 : x; }

static double call(struct reader *r, const char *name, double x) {
    if (strcmp(name, "sqrt") == 0) return x < 0 ? wrong(r, "A root of less than 0") : sqrt(x);
    if (strcmp(name, "sin") == 0) return tidy(sin(angle(r, x)));
    if (strcmp(name, "cos") == 0) return tidy(cos(angle(r, x)));
    if (strcmp(name, "tan") == 0) {
        double bottom = tidy(cos(angle(r, x)));
        return bottom == 0 ? wrong(r, "tan has no value there") : tidy(sin(angle(r, x))) / bottom;
    }
    if (strcmp(name, "asin") == 0) return fabs(x) > 1 ? wrong(r, "asin takes -1 to 1") : as_angle(r, asin(x));
    if (strcmp(name, "acos") == 0) return fabs(x) > 1 ? wrong(r, "acos takes -1 to 1") : as_angle(r, acos(x));
    if (strcmp(name, "atan") == 0) return as_angle(r, atan(x));
    if (strcmp(name, "exp") == 0) return exp(x);
    if (strcmp(name, "ln") == 0) return x <= 0 ? wrong(r, "ln takes more than 0") : log(x);
    if (strcmp(name, "log") == 0) return x <= 0 ? wrong(r, "log takes more than 0") : log10(x);
    if (strcmp(name, "abs") == 0) return fabs(x);
    return wrong(r, "There is no such name");
}

static double read_value(struct reader *r) {
    char name[8];
    size_t n = 0;
    if (r->problem) return 0;
    if (take(r, "(")) {
        double x = read_sum(r);
        while (*r->at == ' ') r->at++;
        if (*r->at != '\0' && !take(r, ")")) return wrong(r, "I do not understand this");
        return x;                               /* those at the end may be left out */
    }
    if (take(r, "π")) return PI;
    if (take(r, "√")) return call(r, "sqrt", read_value(r));
    if (isdigit((unsigned char)*r->at) || *r->at == '.') {
        /* strtod would take "0x10" and "1e5" too: only the second is ours. */
        char number[64], *end;
        size_t length = strspn(r->at, "0123456789.");
        if ((r->at[length] == 'e' || r->at[length] == 'E') &&
            isdigit((unsigned char)r->at[length + 1 + (r->at[length + 1] == '-' || r->at[length + 1] == '+')])) {
            length += 2;
            length += strspn(r->at + length, "0123456789");
        }
        if (length >= sizeof(number)) return wrong(r, "That number is too long");
        snprintf(number, sizeof(number), "%.*s", (int)length, r->at);
        double x = strtod(number, &end);
        if (*end) return wrong(r, "That is not a number");
        r->at += length;
        return x;
    }
    while (isalpha((unsigned char)r->at[n])) n++;
    if (n == 0) return wrong(r, *r->at ? "I do not understand this" : "Something is missing at the end");
    if (n >= sizeof(name)) return wrong(r, "There is no such name");
    for (size_t i = 0; i <= n; i++) name[i] = i < n ? (char)tolower((unsigned char)r->at[i]) : '\0';
    r->at += n;
    if (strcmp(name, "pi") == 0) return PI;
    if (strcmp(name, "e") == 0) return exp(1);
    if (strcmp(name, "ans") == 0) return r->before;
    while (*r->at == ' ') r->at++;
    return call(r, name, read_value(r));
}

static double read_after(struct reader *r) {
    double x = read_value(r);
    for (;;) {
        if (take(r, "%")) x /= 100;
        else if (take(r, "!")) {
            if (x < 0 || x != floor(x) || x > 170) return wrong(r, "! takes whole numbers from 0 to 170");
            double all = 1;
            for (double i = 2; i <= x; i++) all *= i;
            x = all;
        } else return x;
    }
}

static double read_power(struct reader *r) {
    double x = read_after(r);
    if (!take(r, "^")) return x;
    double y = read_sign(r), result = pow(x, y);        /* 2^3^2 is 2^(3^2), and -2^2 is -4 */
    return isnan(result) ? wrong(r, "That power has no value") : result;
}

static double read_sign(struct reader *r) {
    bool minus = false;
    for (;;) {
        if (take(r, "-") || take(r, "−")) minus = !minus;
        else if (!take(r, "+")) break;
    }
    double x = read_power(r);
    return minus ? -x : x;
}

static double read_product(struct reader *r) {
    double x = read_sign(r);
    while (r->problem == NULL) {
        if (take(r, "*") || take(r, "×")) x *= read_sign(r);
        else if (take(r, "/") || take(r, "÷")) {
            double y = read_sign(r);
            if (y == 0) return wrong(r, "Nothing can be divided by 0");
            x /= y;
        } else {
            while (*r->at == ' ') r->at++;
            bool more = *r->at == '(' || isalpha((unsigned char)*r->at) || strncmp(r->at, "π", 2) == 0 || strncmp(r->at, "√", 3) == 0;
            if (!more) return x;
            x *= read_power(r);
        }
    }
    return x;
}

static double read_sum(struct reader *r) {
    double x = read_product(r);
    while (r->problem == NULL) {
        if (take(r, "+")) x += read_product(r);
        else if (take(r, "-") || take(r, "−")) x -= read_product(r);
        else break;
    }
    return x;
}

const char *sum_of(const char *text, double before, int degrees, double *out) {
    struct reader r = { .at = text, .before = before, .degrees = degrees };
    double x = read_sum(&r);
    while (*r.at == ' ') r.at++;
    if (r.problem == NULL && *r.at) r.problem = "I do not understand this";
    if (r.problem == NULL && !isfinite(x)) r.problem = "That is too big";
    *out = r.problem ? 0 : x == 0 ? 0 : x;      /* and not -0 */
    return r.problem;
}
