/* grep [-i] [-v] [-n] [-c] [-l] [-q] [-F] [-E] PATTERN [FILE...]: print
   the lines that match. Exit status 0 if any did, 1 if none, 2 on an
   error.

   Patterns: characters, '.', [abc] [a-z] [^x] [[:digit:]] and the other
   classes, ^ and $, and *, + and ? after any of those (+ and ? are \+ and
   \? without -E). Alternatives with | (\| without -E) at the top level.
   No groups or back-references. -F: the pattern is plain text. */
#include "libc.h"

enum kind { LITERAL, ANY, SET };

struct node {
    enum kind kind;
    char c;
    uint8_t set[32];                /* SET: one bit per byte value */
    char repeat;                    /* 0 once, '*' '+' '?' */
};

#define MAX_NODES 256

struct alternative {
    struct node nodes[MAX_NODES];
    int count;
    bool anchor_start, anchor_end;
};

static struct alternative *alternatives;
static int alternative_count;
static bool ignore_case, invert, show_numbers, count_only, names_only, quiet, fixed, extended;

static void set_bit(uint8_t *set, int c) { set[(unsigned char)c / 8] |= (uint8_t)(1 << (c % 8)); }
static bool has_bit(const uint8_t *set, int c) { return set[(unsigned char)c / 8] & (1 << ((unsigned char)c % 8)); }

static void add_class(uint8_t *set, const char *name) {
    for (int c = 1; c < 256; c++) {
        bool in = strcmp(name, "digit") == 0 ? isdigit(c) : strcmp(name, "alpha") == 0 ? isalpha(c)
                : strcmp(name, "alnum") == 0 ? isalnum(c) : strcmp(name, "space") == 0 ? isspace(c)
                : strcmp(name, "upper") == 0 ? isupper(c) : strcmp(name, "lower") == 0 ? islower(c)
                : strcmp(name, "punct") == 0 ? ispunct(c) : strcmp(name, "xdigit") == 0 ? isxdigit(c)
                : strcmp(name, "blank") == 0 ? isblank(c) : strcmp(name, "print") == 0 ? isprint(c)
                : strcmp(name, "cntrl") == 0 ? iscntrl(c) : strcmp(name, "graph") == 0 ? isgraph(c) : false;
        if (in) set_bit(set, c);
    }
}

/* One alternative, from p to end. False if it is malformed. */
static bool compile(const char *p, const char *end, struct alternative *a) {
    a->count = 0;
    a->anchor_start = a->anchor_end = false;
    if (!fixed && p < end && *p == '^') a->anchor_start = true, p++;
    while (p < end) {
        if (!fixed && *p == '$' && p + 1 == end) {
            a->anchor_end = true;
            break;
        }
        if (a->count == MAX_NODES) return false;
        struct node *n = &a->nodes[a->count++];
        memset(n, 0, sizeof(*n));
        char c = *p++;
        if (fixed) {
            n->kind = LITERAL, n->c = c;
        } else if (c == '.') {
            n->kind = ANY;
        } else if (c == '[') {
            n->kind = SET;
            bool negate = p < end && *p == '^';
            if (negate) p++;
            const char *first = p;
            while (p < end && (*p != ']' || p == first)) {
                if (*p == '[' && p + 1 < end && p[1] == ':') {
                    const char *close = strstr(p, ":]");
                    if (close == NULL || close >= end) return false;
                    char name[16] = "";
                    size_t length = (size_t)(close - p - 2);
                    if (length < sizeof(name)) memcpy(name, p + 2, length);
                    add_class(n->set, name);
                    p = close + 2;
                    continue;
                }
                char low = *p, high = *p;
                if (p + 2 < end && p[1] == '-' && p[2] != ']') high = p[2], p += 2;
                for (int ch = (unsigned char)low; ch <= (unsigned char)high; ch++) set_bit(n->set, ch);
                p++;
            }
            if (p >= end) return false;             /* no ']' */
            p++;
            if (negate) for (int i = 0; i < 32; i++) n->set[i] = (uint8_t)~n->set[i];
            n->set[0] &= (uint8_t)~1;                /* never the '\0' */
        } else if (c == '\\' && p < end) {
            char e = *p++;
            n->kind = LITERAL;
            n->c = e == 't' ? '\t' : e;
            if (e == 'd' || e == 'w' || e == 's') {
                n->kind = SET;
                add_class(n->set, e == 'd' ? "digit" : e == 's' ? "space" : "alnum");
                if (e == 'w') set_bit(n->set, '_');
            }
        } else {
            n->kind = LITERAL, n->c = c;
        }
        if (ignore_case && n->kind == LITERAL && isalpha((unsigned char)n->c)) {
            n->kind = SET;
            set_bit(n->set, tolower((unsigned char)n->c));
            set_bit(n->set, toupper((unsigned char)n->c));
        } else if (ignore_case && n->kind == SET) {
            for (int ch = 'a'; ch <= 'z'; ch++) {
                if (has_bit(n->set, ch) || has_bit(n->set, ch - 32)) set_bit(n->set, ch), set_bit(n->set, ch - 32);
            }
        }
        /* A repeat after it: * always; + and ? with -E, or as \+ \?. */
        if (!fixed && p < end) {
            if (*p == '*') n->repeat = '*', p++;
            else if (extended && (*p == '+' || *p == '?')) n->repeat = *p++;
            else if (!extended && *p == '\\' && p + 1 < end && (p[1] == '+' || p[1] == '?')) n->repeat = p[1], p += 2;
        }
    }
    return true;
}

static bool fits(const struct node *n, char c) {
    if (c == '\0') return false;
    if (n->kind == ANY) return true;
    if (n->kind == LITERAL) return n->c == c;
    return has_bit(n->set, c);
}

/* Do nodes [i, count) match the text at s, to the end if anchored? */
static bool match_here(const struct alternative *a, int i, const char *s) {
    for (; i < a->count; i++) {
        const struct node *n = &a->nodes[i];
        if (n->repeat == 0) {
            if (!fits(n, *s)) return false;
            s++;
            continue;
        }
        /* Take as many as fit, then give them back one by one. */
        const char *start = s;
        if (n->repeat == '+') {
            if (!fits(n, *s)) return false;
            start = ++s;
        }
        const char *far = s;
        if (n->repeat == '?') {
            if (fits(n, *far)) far++;
        } else {
            while (fits(n, *far)) far++;
        }
        for (const char *t = far; t >= start; t--) {
            if (match_here(a, i + 1, t)) return true;
        }
        return false;
    }
    return !a->anchor_end || *s == '\0';
}

static bool line_matches(const char *line) {
    for (int k = 0; k < alternative_count; k++) {
        const struct alternative *a = &alternatives[k];
        if (a->anchor_start) {
            if (match_here(a, 0, line)) return true;
            continue;
        }
        const char *s = line;
        do {
            if (match_here(a, 0, s)) return true;
        } while (*s++);
    }
    return false;
}

static long grep(FILE *in, const char *name, bool show_name) {
    char *line = NULL;
    size_t size = 0;
    ssize_t length;
    long number = 0, matched = 0;
    while ((length = getline(&line, &size, in)) >= 0) {
        number++;
        if (length > 0 && line[length - 1] == '\n') line[--length] = '\0';
        if (line_matches(line) == invert) continue;
        matched++;
        if (quiet) break;
        if (count_only || names_only) continue;
        if (show_name) printf("%s:", name);
        if (show_numbers) printf("%ld:", number);
        puts(line);
    }
    free(line);
    if (count_only) {
        if (show_name) printf("%s:", name);
        printf("%ld\n", matched);
    }
    if (names_only && matched) puts(name);
    return matched;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "ivnclqFE")) != -1) {
        switch (c) {
        case 'i': ignore_case = true; break;
        case 'v': invert = true; break;
        case 'n': show_numbers = true; break;
        case 'c': count_only = true; break;
        case 'l': names_only = true; break;
        case 'q': quiet = true; break;
        case 'F': fixed = true; break;
        case 'E': extended = true; break;
        default: return 2;
        }
    }
    if (optind == argc) {
        fprintf(stderr, "Usage: grep [-ivnclqFE] PATTERN [FILE...]\n");
        return 2;
    }
    /* Split the pattern at its top-level | (\| without -E). */
    const char *pattern = argv[optind++];
    size_t bars = 1;
    for (const char *p = pattern; *p; p++) bars += *p == '|';
    alternatives = calloc(bars, sizeof(struct alternative));
    if (alternatives == NULL) return 2;
    const char *start = pattern;
    for (const char *p = pattern;; p++) {
        bool bar = !fixed && ((extended && *p == '|') || (!extended && p[0] == '\\' && p[1] == '|'));
        if (*p != '\0' && !bar) {
            if (*p == '\\' && p[1] && !bar) p++;
            continue;
        }
        if (!compile(start, p, &alternatives[alternative_count++])) {
            fprintf(stderr, "grep: bad pattern: %s\n", pattern);
            return 2;
        }
        if (*p == '\0') break;
        if (!extended) p++;
        start = p + 1;
    }
    setvbuf(stdout, NULL, isatty(STDOUT_FILENO) ? _IOLBF : _IOFBF, 0);
    long matched = 0;
    int result = 0;
    if (optind == argc) {
        matched = grep(stdin, "(standard input)", false);
    } else {
        bool show_name = argc - optind > 1;
        for (int i = optind; i < argc && !(quiet && matched); i++) {
            FILE *f = fopen(argv[i], "r");
            if (f == NULL) {
                fprintf(stderr, "grep: %s: %s\n", argv[i], strerror(errno));
                result = 2;
                continue;
            }
            matched += grep(f, argv[i], show_name);
            fclose(f);
        }
    }
    if (result) return result;
    return matched ? 0 : 1;
}
