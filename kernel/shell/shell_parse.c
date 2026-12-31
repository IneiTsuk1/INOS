/* See shell_parse.h. */
#include "shell_parse.h"
#include "line.h"
#include "match.h"
#include "path.h"
#include "print.h"
#include "string.h"
#include "vars.h"
#include "vfs.h"

/* ---- Reading a line into tokens ------------------------------------------ */

/* How each operator is written, for error messages. */
static const char *const operator_names[] = {
    [TOKEN_PIPE] = "|", [TOKEN_AND] = "&&", [TOKEN_OR] = "||", [TOKEN_THEN] = ";",
    [TOKEN_TO_FILE] = ">", [TOKEN_ADD_TO_FILE] = ">>", [TOKEN_FROM_FILE] = "<",
    [TOKEN_ERRORS_TO_FILE] = "2>", [TOKEN_ADD_ERRORS_TO_FILE] = "2>>",
};

const char *shell_operator_name(enum token_kind kind) {
    return operator_names[kind];
}

/* Where a word's text is built: a buffer, its size, and how much is used. */
struct sink {
    char *data;
    size_t size, used;
};

/* Add one character to the word being built. */
static bool add_char(struct sink *s, char c) {
    if (s->used == s->size) {
        shell_error("A word is too long once its variables are filled in\n");
        return false;
    }
    s->data[s->used++] = c;
    return true;
}

static bool add_string(struct sink *s, const char *text) {
    while (*text) if (!add_char(s, *text++)) return false;
    return true;
}

static bool is_name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/* *p points at a '$'. Add the value it stands for, and move *p past it:
   $NAME, ${NAME}, or $? for the last command's result. A '$' that is not
   followed by a name stays a '$'. A variable that does not exist is empty. */
static bool add_variable(struct sink *s, const char **p) {
    const char *after = *p + 1;
    if (*after == '?') {
        *p = after + 1;
        char digits[12];
        int count = 0;
        int last_status = shell_last_status();
        unsigned value = last_status < 0 ? -last_status : last_status;
        do digits[count++] = '0' + value % 10; while ((value /= 10) > 0);
        if (last_status < 0 && !add_char(s, '-')) return false;
        while (count > 0) if (!add_char(s, digits[--count])) return false;
        return true;
    }
    const char *name = after;
    size_t length = 0;
    if (*after == '{') {                         /* ${NAME}: the name ends at '}' */
        name = after + 1;
        while (name[length] && name[length] != '}') length++;
        if (name[length] != '}' || !var_valid_name(name, length)) {
            shell_error("Bad ${...}: write it as ${NAME}\n");
            return false;
        }
        *p = name + length + 1;
    } else {
        while (is_name_char(name[length])) length++;
        if (length == 0 || (name[0] >= '0' && name[0] <= '9')) {
            *p = after;
            return add_char(s, '$');             /* just a dollar sign */
        }
        *p = name + length;
    }
    const char *value = var_get(name, length);
    return value == NULL || add_string(s, value);
}

static bool is_operator(char c) {
    return c == '|' || c == '&' || c == '>' || c == '<' || c == ';';
}

/* Operators that join two commands, rather than redirect one. */
bool shell_joins_commands(enum token_kind kind) {
    return kind == TOKEN_PIPE || kind == TOKEN_AND || kind == TOKEN_OR || kind == TOKEN_THEN;
}

/* Copy the word that starts at *p into `s`, without its quotes, filling in
   variables everywhere but inside '...', and move *p past it. *quoted
   says if any part was quoted (quoted words are not expanded further). */
static bool build_word(const char **p, struct sink *s, bool *quoted) {
    const char *q = *p;
    *quoted = false;
    /* "~" at the start of a word is the home directory: ~ and ~/notes. */
    if (q[0] == '~' && (q[1] == '/' || q[1] == ' ' || q[1] == '\0' || is_operator(q[1]))) {
        const char *home = var_get("HOME", 4);
        if (!add_string(s, home ? home : HOME_DIR)) return false;
        q++;
    }
    while (*q && *q != ' ' && !is_operator(*q)) {
        bool ok = true;
        if (*q == '\'') {                         /* '...': every character as it is */
            q++;
            *quoted = true;
            while (ok && *q && *q != '\'') ok = add_char(s, *q++);
            if (ok && *q != '\'') {
                shell_error("Missing closing '\n");
                return false;
            }
            q++;
        } else if (*q == '"') {                   /* "...": spaces kept, $ filled in */
            q++;
            *quoted = true;
            while (ok && *q && *q != '"') {
                if (*q == '$') ok = add_variable(s, &q);
                else if (*q == '\\' && (q[1] == '"' || q[1] == '$' || q[1] == '\\')) {
                    ok = add_char(s, q[1]);       /* \" \$ and \\ inside quotes */
                    q += 2;
                } else ok = add_char(s, *q++);
            }
            if (ok && *q != '"') {
                shell_error("Missing closing \"\n");
                return false;
            }
            q++;
        } else if (*q == '\\' && q[1]) {         /* \x: the next character as it is */
            *quoted = true;
            ok = add_char(s, q[1]);
            q += 2;
        } else if (*q == '$') {
            ok = add_variable(s, &q);
        } else {
            ok = add_char(s, *q++);
        }
        if (!ok) return false;
    }
    *p = q;
    return true;
}

/* The text of word token `t`, built now, so that variables have the value
   they have now: in "cd x; echo $PWD", $PWD is read after cd has run. */
bool shell_word_text(const struct token *t, char *out, size_t size, bool *quoted) {
    struct sink s = { out, size - 1, 0 };
    const char *p = t->source;
    if (!build_word(&p, &s, quoted)) return false;
    out[s.used] = '\0';
    return true;
}

/* Every |, && and || needs a command on both sides: "ls |" and
   "a && && b" are mistakes. ";" only needs one before it, so "ls;" is
   fine. Check the whole line before running any of it. */
bool shell_check_operators(const struct token *tokens, int count) {
    for (int i = 0; i < count; i++) {
        if (!shell_joins_commands(tokens[i].kind)) continue;
        bool before = i > 0 && tokens[i - 1].kind == TOKEN_WORD;
        bool after = i + 1 < count && !shell_joins_commands(tokens[i + 1].kind);
        if (tokens[i].kind == TOKEN_THEN && i + 1 == count) after = true;
        if (!before || !after) {
            shell_error("%s needs a command on both sides\n", operator_names[tokens[i].kind]);
            return false;
        }
    }
    return true;
}

/* Cut `line` into tokens. Returns how many, or -1 after printing an error.
   Words are only checked here, for closing quotes; their text is built
   when their command runs. */
int shell_tokenize(const char *line, struct token *tokens) {
    int count = 0;
    const char *p = line;
    for (;;) {
        while (*p == ' ') p++;
        if (*p == '\0') return count;
        if (count == MAX_TOKENS) {
            shell_error("Too many words and operators: at most %d\n", MAX_TOKENS);
            return -1;
        }
        struct token *t = &tokens[count++];
        t->source = NULL;
        /* Longest first: "2>>" before "2>", "||" before "|". "2>" only
           counts at the start of a word, so "file2>x" is file2 then >. */
        if (p[0] == '2' && p[1] == '>' && p[2] == '>') { t->kind = TOKEN_ADD_ERRORS_TO_FILE; p += 3; continue; }
        if (p[0] == '2' && p[1] == '>')  { t->kind = TOKEN_ERRORS_TO_FILE; p += 2; continue; }
        if (p[0] == '&' && p[1] == '&')  { t->kind = TOKEN_AND;         p += 2; continue; }
        if (p[0] == '|' && p[1] == '|')  { t->kind = TOKEN_OR;          p += 2; continue; }
        if (p[0] == '>' && p[1] == '>')  { t->kind = TOKEN_ADD_TO_FILE; p += 2; continue; }
        if (p[0] == '>')                 { t->kind = TOKEN_TO_FILE;     p += 1; continue; }
        if (p[0] == '<')                 { t->kind = TOKEN_FROM_FILE;   p += 1; continue; }
        if (p[0] == '|')                 { t->kind = TOKEN_PIPE;        p += 1; continue; }
        if (p[0] == ';')                 { t->kind = TOKEN_THEN;        p += 1; continue; }
        if (p[0] == '&') {
            shell_error("& on its own (run in the background) is not supported: use start\n");
            return -1;
        }
        /* A word. Build it once into a scratch buffer, only to find where
           it ends and to catch a missing quote now. */
        static char scratch[1024];
        struct sink s = { scratch, sizeof(scratch), 0 };
        bool quoted;
        t->kind = TOKEN_WORD;
        t->source = p;
        if (!build_word(&p, &s, &quoted)) return -1;
    }
}

/* ---- Expanding words: {001..100}, * and ? -------------------------------- */

bool shell_add_word(struct words *w, const char *text, size_t length) {
    if (w->argc == MAX_ARGS || w->used + length + 1 > sizeof(w->space)) {
        shell_error("Too many words: at most %d\n", MAX_ARGS);
        return false;
    }
    char *copy = w->space + w->used;
    memcpy(copy, text, length);
    copy[length] = '\0';
    w->used += length + 1;
    w->argv[w->argc++] = copy;
    return true;
}

/* For the vfs_list callback: what to match and where the names go. */
struct glob {
    struct words *words;
    const char *dir;                /* "docs/" in "docs/a*.txt", or "" */
    const char *pattern;            /* "*.txt"                          */
    bool ok;
};

static bool add_match(const struct vfs_node *entry, void *context) {
    struct glob *g = context;
    /* Names starting with '.' are hidden: only ".*" patterns find them. */
    if (entry->name[0] == '.' && g->pattern[0] != '.') return true;
    if (!wildcard_match(g->pattern, entry->name)) return true;
    char full[PATH_MAX];
    size_t d = strlen(g->dir), n = strlen(entry->name);
    if (d + n + 1 > sizeof(full)) return true;
    memcpy(full, g->dir, d);
    memcpy(full + d, entry->name, n + 1);
    g->ok = shell_add_word(g->words, full, d + n);
    return g->ok;
}

/* "*.txt" becomes every name that fits, sorted. A word without * or ?,
   or one that fits nothing, stays as it is. */
static bool expand_wildcards(struct words *w, const char *word) {
    size_t length = strlen(word);
    if (!has_wildcards(word) || !shell_files_ready()) return shell_add_word(w, word, length);
    size_t slash = length;                       /* the pattern is after the last '/' */
    while (slash > 0 && word[slash - 1] != '/') slash--;
    char dir_part[PATH_MAX], dir[PATH_MAX];
    if (slash >= sizeof(dir_part)) return shell_add_word(w, word, length);
    memcpy(dir_part, word, slash);
    dir_part[slash] = '\0';
    if (has_wildcards(dir_part) || !path_resolve(shell_cwd(), slash ? dir_part : ".", dir)) {
        return shell_add_word(w, word, length);        /* a pattern in a directory name: not supported */
    }
    int first = w->argc;
    struct glob g = { w, dir_part, word + slash, true };
    vfs_list(dir, add_match, &g);
    if (!g.ok) return false;
    if (w->argc == first) return shell_add_word(w, word, length);   /* no match: keep it */
    /* Sort what was added, so "rm file-*" goes in order. */
    for (int i = first + 1; i < w->argc; i++) {
        char *e = w->argv[i];
        int j = i - 1;
        while (j >= first && strcmp(w->argv[j], e) > 0) {
            w->argv[j + 1] = w->argv[j];
            j--;
        }
        w->argv[j + 1] = e;
    }
    return true;
}

/* Read a number at *p, moving past it; false if there are no digits. */
static bool read_number(const char **p, int *out, size_t *digits) {
    int n = 0;
    *digits = 0;
    while (**p >= '0' && **p <= '9') {
        n = n * 10 + (*(*p)++ - '0');
        (*digits)++;
    }
    *out = n;
    return *digits > 0;
}

/* "file-{001..100}.txt" becomes file-001.txt, file-002.txt, ... file-100.txt.
   Each result then has its wildcards expanded. */
bool shell_expand_word(struct words *w, const char *word) {
    const char *open = word;
    while (*open && *open != '{') open++;
    const char *p = open + 1;
    int from, to;
    size_t from_digits, to_digits;
    if (*open != '{' || !read_number(&p, &from, &from_digits) || p[0] != '.' || p[1] != '.') {
        return expand_wildcards(w, word);        /* no {A..B} here */
    }
    p += 2;
    if (!read_number(&p, &to, &to_digits) || *p != '}') return expand_wildcards(w, word);
    const char *after = p + 1;                   /* the ".txt" part */

    /* A leading zero, as in 001, means: pad every number to that width. */
    size_t width = 0;
    if ((open[1] == '0' && from_digits > 1) || (p[-to_digits] == '0' && to_digits > 1)) {
        width = from_digits > to_digits ? from_digits : to_digits;
    }
    int step = from <= to ? 1 : -1;              /* {5..1} counts down */
    for (int n = from; ; n += step) {
        char made[LINE_MAX + 16];
        size_t used = open - word;
        if (used >= sizeof(made) - 16) return expand_wildcards(w, word);
        memcpy(made, word, used);                /* the "file-" part */
        char digits[12];
        size_t count = 0;
        int v = n;
        do { digits[count++] = '0' + v % 10; v /= 10; } while (v > 0);
        while (count < width) digits[count++] = '0';
        while (count > 0) made[used++] = digits[--count];
        size_t rest = strlen(after);
        if (used + rest >= sizeof(made)) return expand_wildcards(w, word);
        memcpy(made + used, after, rest + 1);
        if (!expand_wildcards(w, made)) return false;
        if (n == to) return true;
    }
}

/* ---- Numbers that commands are given ------------------------------------- */

/* Read a decimal number. False if `text` is not one. */
bool shell_parse_number(const char *text, uint32_t *out) {
    if (*text < '0' || *text > '9') return false;
    uint32_t value = 0;
    while (*text >= '0' && *text <= '9') value = value * 10 + (*text++ - '0');
    *out = value;
    return *text == '\0';
}

/* A hex address, with or without 0x. False if `text` is not one. */
bool shell_parse_address(const char *text, uint64_t *out) {
    const char *p = text;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    uint64_t address = 0;
    for (; *p; p++) {
        int digit = *p >= '0' && *p <= '9' ? *p - '0'
                  : *p >= 'a' && *p <= 'f' ? *p - 'a' + 10
                  : *p >= 'A' && *p <= 'F' ? *p - 'A' + 10 : -1;
        if (digit < 0) return false;
        address = address * 16 + (uint64_t)digit;
    }
    *out = address;
    return true;
}

/* Parse a whole number, maybe negative. False if it is not one. */
bool shell_parse_int(const char *text, int *out) {
    bool negative = *text == '-';
    if (negative || *text == '+') text++;
    if (*text == '\0') return false;
    int value = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || value > 100000) return false;
        value = value * 10 + (*text - '0');
    }
    *out = negative ? -value : value;
    return true;
}
