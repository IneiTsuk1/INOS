/* sh: a POSIX-style shell for programs.

     sh                  read commands from standard input (with a prompt
                         if it is a terminal)
     sh FILE [ARGS]      run a script; $1... are ARGS
     sh -c TEXT [ARGS]   run TEXT; $0 is the first of ARGS

   It has pipelines that really run at once (each command is its own
   process, joined by kernel pipes), redirections (< > >> 2> 2>&1 <<EOF),
   ; & && || !, variables and the environment, $? $$ $! $# $@ $* $0-$9,
   ${VAR:-x} ${VAR:=x} ${VAR:+x} ${#VAR} ${VAR#p} ${VAR%p}, $(command)
   and `command`, $((arithmetic)), quotes, wildcards, ~, if/elif/else,
   while, until, for, case, { }, ( ), functions, and the builtins
   cd pwd exit export unset set shift echo test [ true false read wait
   eval . source exec return break continue type umask jobs fg bg kill.
   In a terminal window it has job control: Ctrl+Z, fg and bg.

   The work goes: read a complete command (more lines if it is not
   finished), parse it into a tree, run the tree. Words stay as written
   until they run, then are expanded: parameters, commands and
   arithmetic, then split into fields, then wildcards, then quotes go. */
#include <limits.h>
#include "libc.h"
#include "lineedit.h"

/* ---- Memory for parse trees ---- */

/* Each command's tree lives in an arena, freed when it has run, unless
   it defined a function (whose body must stay). */
struct arena {
    struct arena_block *blocks;
    bool keep;
};

struct arena_block {
    struct arena_block *next;
    size_t used, size;
    char data[];
};

static struct arena *arena;

static void *out_of_memory(void) {
    fprintf(stderr, "sh: out of memory\n");
    exit(2);
}

static void *arena_alloc(size_t n) {
    n = (n + 15) & ~(size_t)15;
    struct arena_block *b = arena->blocks;
    if (b == NULL || b->used + n > b->size) {
        size_t size = n > 16384 ? n : 16384;
        b = malloc(sizeof(*b) + size);
        if (b == NULL) return out_of_memory();
        b->next = arena->blocks;
        b->used = 0;
        b->size = size;
        arena->blocks = b;
    }
    void *p = b->data + b->used;
    b->used += n;
    memset(p, 0, n);
    return p;
}

static char *arena_strndup(const char *s, size_t n) {
    char *p = arena_alloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static void arena_free(struct arena *a) {
    if (a == NULL || a->keep) return;
    while (a->blocks) {
        struct arena_block *next = a->blocks->next;
        free(a->blocks);
        a->blocks = next;
    }
    free(a);
}

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    return p ? p : out_of_memory();
}

static char *xstrdup(const char *s) {
    char *p = strdup(s);
    return p ? p : out_of_memory();
}

/* A growing string. */
struct text {
    char *s;
    size_t length, size;
};

static void text_add(struct text *t, const char *s, size_t n) {
    if (t->length + n + 1 > t->size) {
        size_t size = t->size ? t->size * 2 : 64;
        while (size < t->length + n + 1) size *= 2;
        char *bigger = realloc(t->s, size);
        if (bigger == NULL) out_of_memory();
        t->s = bigger;
        t->size = size;
    }
    memcpy(t->s + t->length, s, n);
    t->length += n;
    t->s[t->length] = '\0';
}

static void text_char(struct text *t, char c) { text_add(t, &c, 1); }
static void text_string(struct text *t, const char *s) { text_add(t, s, strlen(s)); }

/* ---- The parse tree ---- */

enum node_type {
    N_SIMPLE, N_PIPELINE, N_AND, N_OR, N_LIST, N_BACKGROUND, N_NOT,
    N_IF, N_WHILE, N_UNTIL, N_FOR, N_CASE, N_GROUP, N_SUBSHELL, N_FUNCTION,
};

enum redirect_kind { R_IN, R_OUT, R_APPEND, R_DUP_OUT, R_DUP_IN, R_HEREDOC, R_READ_WRITE };

struct redirect {
    enum redirect_kind kind;
    int fd;                         /* the descriptor it changes */
    char *word;                     /* the file, the other descriptor, or the here-document's text */
    bool expand;                    /* here-document: expand $ in it (delimiter not quoted) */
    struct redirect *next;
};

struct case_item {
    char **patterns;
    int pattern_count;
    struct node *body;
    struct case_item *next;
};

struct node {
    enum node_type type;
    char **words;                   /* N_SIMPLE: as written; N_FOR: the list */
    int word_count;
    bool has_in;                    /* N_FOR: "in" given (else "$@") */
    struct redirect *redirects;
    struct node *a, *b, *c;         /* the parts: see run() */
    struct node **stages;           /* N_PIPELINE */
    int stage_count;
    char *name;                     /* N_FOR: the variable; N_FUNCTION: the name */
    char *text;                     /* a pipeline, or && || and &: how it was typed, for jobs */
    struct case_item *cases;
    int line;
};

static struct node *new_node(enum node_type type, int line) {
    struct node *n = arena_alloc(sizeof(*n));
    n->type = type;
    n->line = line;
    return n;
}

/* ---- Input and the lexer ---- */

static struct {
    struct text buffer;             /* what has been read so far */
    size_t pos;                     /* where the lexer is */
    int line;
    bool from_file;                 /* all of it is in the buffer */
    bool incomplete;                /* the command ran past the end of the input */
    bool error;                     /* a syntax error was reported */
    const char *name;               /* for messages: "sh" or the script */
} in;

enum token_type {
    T_WORD, T_NEWLINE, T_SEMI, T_AMP, T_PIPE, T_AND, T_OR, T_LPAREN, T_RPAREN, T_DSEMI,
    T_LESS, T_GREAT, T_DGREAT, T_GREATAND, T_LESSAND, T_DLESS, T_DLESSDASH, T_LESSGREAT, T_EOF,
};

struct token {
    enum token_type type;
    char *text;                     /* T_WORD: as written */
    int fd;                         /* a redirection's number: 2> is 2; -1 if none */
    bool quoted;                    /* T_WORD: any quoting in it */
};

static struct token token;          /* the current one */
static bool have_token;
static size_t token_start;          /* where it is in the input */

/* Here-documents wait for the end of their line. */
struct pending_heredoc {
    struct redirect *redirect;
    char *delimiter;
    bool strip_tabs;
};
static struct pending_heredoc heredocs[16];
static int heredoc_count;

static void syntax_error(const char *what) {
    if (in.incomplete || in.error) return;
    in.error = true;
    fprintf(stderr, "%s: line %d: syntax error: %s\n", in.name, in.line, what);
}

static char peek_char(size_t ahead) {
    size_t at = in.pos + ahead;
    return at < in.buffer.length ? in.buffer.s[at] : '\0';
}

static bool at_end(void) { return in.pos >= in.buffer.length; }

/* Skip a quoted or nested piece starting at in.pos (which is at its
   opening character); false if the input ends first. */
static bool skip_nested(void);

static bool skip_single_quotes(void) {
    in.pos++;
    while (!at_end() && in.buffer.s[in.pos] != '\'') {
        if (in.buffer.s[in.pos] == '\n') in.line++;
        in.pos++;
    }
    if (at_end()) return false;
    in.pos++;
    return true;
}

static bool skip_double_quotes(void) {
    in.pos++;
    while (!at_end() && in.buffer.s[in.pos] != '"') {
        char c = in.buffer.s[in.pos];
        if (c == '\\' && in.pos + 1 < in.buffer.length) {
            in.pos += 2;
        } else if (c == '$' && (peek_char(1) == '(' || peek_char(1) == '{')) {
            in.pos++;
            if (!skip_nested()) return false;
        } else if (c == '`') {
            if (!skip_nested()) return false;
        } else {
            if (c == '\n') in.line++;
            in.pos++;
        }
    }
    if (at_end()) return false;
    in.pos++;
    return true;
}

/* At '(' , '{' or '`': to just past its match. */
static bool skip_nested(void) {
    char open = in.buffer.s[in.pos];
    char close = open == '(' ? ')' : open == '{' ? '}' : '`';
    int depth = 1;
    in.pos++;
    while (!at_end()) {
        char c = in.buffer.s[in.pos];
        if (c == '\\' && in.pos + 1 < in.buffer.length) {
            in.pos += 2;
            continue;
        }
        if (c == '\'' && open != '`') {
            if (!skip_single_quotes()) return false;
            continue;
        }
        if (c == '"' && open != '`') {
            if (!skip_double_quotes()) return false;
            continue;
        }
        if (c == '\n') in.line++;
        in.pos++;
        if (c == close && open != close) {
            if (--depth == 0) return true;
        } else if (c == close) {
            return true;                        /* ` ... ` */
        } else if (c == open) {
            depth++;
        }
    }
    return false;
}

static bool is_operator_char(char c) {
    return c == '|' || c == '&' || c == ';' || c == '<' || c == '>' || c == '(' || c == ')';
}

static bool read_heredocs(void);

static bool next_token_raw(struct token *t) {
    t->fd = -1;
    t->quoted = false;
    t->text = NULL;
    for (;;) {
        while (peek_char(0) == ' ' || peek_char(0) == '\t') in.pos++;
        if (peek_char(0) == '\\' && peek_char(1) == '\n') {     /* a line goes on */
            in.pos += 2;
            in.line++;
            continue;
        }
        if (peek_char(0) == '#') {
            while (!at_end() && peek_char(0) != '\n') in.pos++;
        }
        break;
    }
    token_start = in.pos;
    if (at_end()) {
        t->type = T_EOF;
        return true;
    }
    char c = peek_char(0);
    if (c == '\n') {
        in.pos++;
        in.line++;
        t->type = T_NEWLINE;
        return read_heredocs();
    }
    /* A number right before < or > is the descriptor: 2>file. */
    size_t start = in.pos;
    if (isdigit((unsigned char)c)) {
        size_t p = in.pos;
        while (p < in.buffer.length && isdigit((unsigned char)in.buffer.s[p])) p++;
        if (p < in.buffer.length && (in.buffer.s[p] == '<' || in.buffer.s[p] == '>')) {
            t->fd = atoi(in.buffer.s + in.pos);
            in.pos = p;
            c = peek_char(0);
        }
    }
    if (is_operator_char(c)) {
        char d = peek_char(1);
        int length = 1;
        switch (c) {
        case '|': t->type = d == '|' ? (length = 2, T_OR) : T_PIPE; break;
        case '&': t->type = d == '&' ? (length = 2, T_AND) : T_AMP; break;
        case ';': t->type = d == ';' ? (length = 2, T_DSEMI) : T_SEMI; break;
        case '(': t->type = T_LPAREN; break;
        case ')': t->type = T_RPAREN; break;
        case '<':
            if (d == '<') {
                length = peek_char(2) == '-' ? 3 : 2;
                t->type = length == 3 ? T_DLESSDASH : T_DLESS;
            } else if (d == '&') {
                length = 2, t->type = T_LESSAND;
            } else if (d == '>') {
                length = 2, t->type = T_LESSGREAT;
            } else {
                t->type = T_LESS;
            }
            break;
        case '>':
            if (d == '>') length = 2, t->type = T_DGREAT;
            else if (d == '&') length = 2, t->type = T_GREATAND;
            else if (d == '|') length = 2, t->type = T_GREAT;
            else t->type = T_GREAT;
            break;
        }
        if (t->fd >= 0 && t->type != T_LESS && t->type != T_GREAT && t->type != T_DGREAT &&
            t->type != T_GREATAND && t->type != T_LESSAND && t->type != T_DLESS &&
            t->type != T_DLESSDASH && t->type != T_LESSGREAT) {
            in.pos = start;                     /* "2|": the 2 is a word after all */
            t->fd = -1;
        } else {
            in.pos += length;
            return true;
        }
    }
    /* A word: up to a blank or an operator, outside quotes. */
    start = in.pos;
    while (!at_end()) {
        c = peek_char(0);
        if (c == ' ' || c == '\t' || c == '\n' || is_operator_char(c)) break;
        if (c == '\\') {
            t->quoted = true;
            if (peek_char(1) == '\0') {
                in.pos++;
                break;
            }
            in.pos += 2;
        } else if (c == '\'') {
            t->quoted = true;
            if (!skip_single_quotes()) return in.incomplete = true, false;
        } else if (c == '"') {
            t->quoted = true;
            if (!skip_double_quotes()) return in.incomplete = true, false;
        } else if (c == '`' || (c == '$' && (peek_char(1) == '(' || peek_char(1) == '{'))) {
            if (c == '$') in.pos++;
            if (!skip_nested()) return in.incomplete = true, false;
        } else {
            in.pos++;
        }
    }
    t->type = T_WORD;
    t->text = arena_strndup(in.buffer.s + start, in.pos - start);
    return true;
}

static struct token *peek(void) {
    if (!have_token) {
        if (in.incomplete || in.error || !next_token_raw(&token)) {
            token.type = T_EOF;
            token.text = NULL;
        }
        have_token = true;
    }
    return &token;
}

static void consume(void) { have_token = false; }

static bool is_word(const char *word) {
    struct token *t = peek();
    return t->type == T_WORD && !t->quoted && strcmp(t->text, word) == 0;
}

/* The words that start or end compound commands. */
static bool is_reserved(const char *s) {
    static const char *words[] = { "if", "then", "else", "elif", "fi", "do", "done", "while",
                                   "until", "for", "in", "case", "esac", "{", "}", "!", NULL };
    for (int i = 0; words[i]; i++) if (strcmp(s, words[i]) == 0) return true;
    return false;
}

/* Strip the quotes from a here-document's delimiter word. */
static char *unquote_simple(const char *word, bool *quoted) {
    struct text t = { 0 };
    *quoted = false;
    for (const char *p = word; *p; p++) {
        if (*p == '\'' || *p == '"') {
            *quoted = true;
            continue;
        }
        if (*p == '\\' && p[1]) {
            *quoted = true;
            p++;
        }
        text_char(&t, *p);
    }
    char *s = arena_strndup(t.s ? t.s : "", t.length);
    free(t.s);
    return s;
}

/* After a newline: the bodies of the here-documents on that line. */
static bool read_heredocs(void) {
    for (int i = 0; i < heredoc_count; i++) {
        struct pending_heredoc *h = &heredocs[i];
        struct text body = { 0 };
        for (;;) {
            if (at_end()) {
                free(body.s);
                in.incomplete = true;
                return false;
            }
            size_t line_start = in.pos;
            while (!at_end() && peek_char(0) != '\n') in.pos++;
            if (at_end() && !in.from_file) {    /* the line is not all here yet */
                in.pos = line_start;
                free(body.s);
                in.incomplete = true;
                return false;
            }
            const char *line = in.buffer.s + line_start;
            size_t length = in.pos - line_start;
            if (!at_end()) in.pos++;
            in.line++;
            if (h->strip_tabs) while (length > 0 && *line == '\t') line++, length--;
            if (length == strlen(h->delimiter) && memcmp(line, h->delimiter, length) == 0) break;
            text_add(&body, line, length);
            text_char(&body, '\n');
        }
        h->redirect->word = arena_strndup(body.s ? body.s : "", body.length);
        free(body.s);
    }
    heredoc_count = 0;
    return true;
}

/* ---- The parser ---- */

static struct node *parse_list(void);
static struct node *parse_command(void);

static void skip_newlines(void) {
    while (peek()->type == T_NEWLINE) consume();
}

static bool expect_word(const char *word) {
    skip_newlines();
    if (is_word(word)) {
        consume();
        return true;
    }
    if (peek()->type == T_EOF) in.incomplete = true;
    char message[64];
    snprintf(message, sizeof(message), "expected \"%s\"", word);
    syntax_error(message);
    return false;
}

/* Is the current token one that ends a list here? */
static bool ends_list(void) {
    struct token *t = peek();
    if (t->type == T_EOF || t->type == T_RPAREN || t->type == T_DSEMI) return true;
    if (t->type != T_WORD || t->quoted) return false;
    static const char *enders[] = { "then", "else", "elif", "fi", "do", "done", "esac", "}", NULL };
    for (int i = 0; enders[i]; i++) if (strcmp(t->text, enders[i]) == 0) return true;
    return false;
}

static bool parse_redirect(struct redirect **list) {
    struct token *t = peek();
    enum token_type type = t->type;
    int fd = t->fd;
    if (type < T_LESS || type > T_LESSGREAT) return false;
    consume();
    struct token *w = peek();
    if (w->type != T_WORD) {
        if (w->type == T_EOF) in.incomplete = true;
        syntax_error("a redirection needs a word after it");
        return false;
    }
    struct redirect *r = arena_alloc(sizeof(*r));
    switch (type) {
    case T_LESS: r->kind = R_IN; r->fd = fd < 0 ? 0 : fd; break;
    case T_GREAT: r->kind = R_OUT; r->fd = fd < 0 ? 1 : fd; break;
    case T_DGREAT: r->kind = R_APPEND; r->fd = fd < 0 ? 1 : fd; break;
    case T_GREATAND: r->kind = R_DUP_OUT; r->fd = fd < 0 ? 1 : fd; break;
    case T_LESSAND: r->kind = R_DUP_IN; r->fd = fd < 0 ? 0 : fd; break;
    case T_LESSGREAT: r->kind = R_READ_WRITE; r->fd = fd < 0 ? 0 : fd; break;
    default: {
        r->kind = R_HEREDOC;
        r->fd = fd < 0 ? 0 : fd;
        if (heredoc_count == (int)(sizeof(heredocs) / sizeof(heredocs[0]))) {
            syntax_error("too many here-documents on one line");
            return false;
        }
        bool quoted;
        struct pending_heredoc *h = &heredocs[heredoc_count++];
        h->redirect = r;
        h->delimiter = unquote_simple(w->text, &quoted);
        h->strip_tabs = type == T_DLESSDASH;
        r->expand = !quoted;
        r->word = "";
        break;
    }
    }
    if (r->kind != R_HEREDOC) r->word = w->text;
    consume();
    /* Keep them in the order written. */
    while (*list) list = &(*list)->next;
    *list = r;
    return true;
}

static bool valid_name(const char *s, size_t n) {
    if (n == 0 || !(isalpha((unsigned char)s[0]) || s[0] == '_')) return false;
    for (size_t i = 1; i < n; i++) if (!(isalnum((unsigned char)s[i]) || s[i] == '_')) return false;
    return true;
}

static struct node *parse_simple(void) {
    struct node *n = new_node(N_SIMPLE, in.line);
    char **words = NULL;
    int count = 0, room = 0;
    for (;;) {
        struct token *t = peek();
        if (t->type == T_WORD) {
            if (count == room) {
                room = room ? room * 2 : 8;
                char **bigger = arena_alloc(sizeof(char *) * (size_t)room);
                if (count) memcpy(bigger, words, sizeof(char *) * (size_t)count);
                words = bigger;
            }
            words[count++] = t->text;
            consume();
            /* name() { ... }: a function. */
            if (count == 1 && peek()->type == T_LPAREN && valid_name(words[0], strlen(words[0]))) {
                consume();
                if (peek()->type != T_RPAREN) {
                    syntax_error("expected \")\" after the function's name");
                    return NULL;
                }
                consume();
                skip_newlines();
                struct node *f = new_node(N_FUNCTION, in.line);
                f->name = words[0];
                f->a = parse_command();
                if (f->a == NULL) {
                    if (peek()->type == T_EOF) in.incomplete = true;
                    syntax_error("a function needs a body");
                    return NULL;
                }
                arena->keep = true;
                return f;
            }
        } else if (!parse_redirect(&n->redirects)) {
            break;
        }
        if (in.error || in.incomplete) return NULL;
    }
    if (count == 0 && n->redirects == NULL) return NULL;
    n->words = words;
    n->word_count = count;
    return n;
}

static struct node *parse_compound_list(const char *end1, const char *end2, const char *end3) {
    skip_newlines();
    struct node *n = parse_list();
    if (in.error || in.incomplete) return NULL;
    if (!is_word(end1) && !(end2 && is_word(end2)) && !(end3 && is_word(end3))) {
        if (peek()->type == T_EOF) in.incomplete = true;
        char message[64];
        snprintf(message, sizeof(message), "expected \"%s\"", end1);
        syntax_error(message);
        return NULL;
    }
    if (n == NULL) {
        syntax_error("an empty command list");
        return NULL;
    }
    return n;
}

static struct node *parse_if(void) {
    struct node *n = new_node(N_IF, in.line);
    consume();                                  /* if or elif */
    if ((n->a = parse_compound_list("then", NULL, NULL)) == NULL) return NULL;
    consume();
    if ((n->b = parse_compound_list("fi", "else", "elif")) == NULL) return NULL;
    if (is_word("elif")) {
        n->c = parse_if();                      /* takes the fi */
        return n->c ? n : NULL;
    }
    if (is_word("else")) {
        consume();
        if ((n->c = parse_compound_list("fi", NULL, NULL)) == NULL) return NULL;
    }
    consume();                                  /* fi */
    return n;
}

static struct node *parse_loop(enum node_type type) {
    struct node *n = new_node(type, in.line);
    consume();
    if ((n->a = parse_compound_list("do", NULL, NULL)) == NULL) return NULL;
    consume();
    if ((n->b = parse_compound_list("done", NULL, NULL)) == NULL) return NULL;
    consume();
    return n;
}

static struct node *parse_for(void) {
    struct node *n = new_node(N_FOR, in.line);
    consume();
    struct token *t = peek();
    if (t->type != T_WORD || !valid_name(t->text, strlen(t->text))) {
        if (t->type == T_EOF) in.incomplete = true;
        syntax_error("for needs a variable name");
        return NULL;
    }
    n->name = t->text;
    consume();
    skip_newlines();
    if (is_word("in")) {
        consume();
        n->has_in = true;
        int room = 0;
        while (peek()->type == T_WORD) {
            if (n->word_count == room) {
                room = room ? room * 2 : 8;
                char **bigger = arena_alloc(sizeof(char *) * (size_t)room);
                if (n->word_count) memcpy(bigger, n->words, sizeof(char *) * (size_t)n->word_count);
                n->words = bigger;
            }
            n->words[n->word_count++] = peek()->text;
            consume();
        }
        if (peek()->type != T_SEMI && peek()->type != T_NEWLINE) {
            if (peek()->type == T_EOF) in.incomplete = true;
            syntax_error("expected \";\" or a newline after the for list");
            return NULL;
        }
        consume();
    } else if (peek()->type == T_SEMI) {
        consume();
    }
    if (!expect_word("do")) return NULL;
    if ((n->b = parse_compound_list("done", NULL, NULL)) == NULL) return NULL;
    consume();
    return n;
}

static struct node *parse_case(void) {
    struct node *n = new_node(N_CASE, in.line);
    consume();
    if (peek()->type != T_WORD) {
        if (peek()->type == T_EOF) in.incomplete = true;
        syntax_error("case needs a word");
        return NULL;
    }
    n->name = peek()->text;
    consume();
    if (!expect_word("in")) return NULL;
    struct case_item **tail = &n->cases;
    for (;;) {
        skip_newlines();
        if (is_word("esac")) {
            consume();
            return n;
        }
        if (peek()->type == T_EOF) {
            in.incomplete = true;
            return NULL;
        }
        struct case_item *item = arena_alloc(sizeof(*item));
        if (peek()->type == T_LPAREN) consume();
        int room = 0;
        for (;;) {
            if (peek()->type != T_WORD) {
                if (peek()->type == T_EOF) in.incomplete = true;
                syntax_error("expected a pattern");
                return NULL;
            }
            if (item->pattern_count == room) {
                room = room ? room * 2 : 4;
                char **bigger = arena_alloc(sizeof(char *) * (size_t)room);
                if (item->pattern_count) memcpy(bigger, item->patterns, sizeof(char *) * (size_t)item->pattern_count);
                item->patterns = bigger;
            }
            item->patterns[item->pattern_count++] = peek()->text;
            consume();
            if (peek()->type == T_PIPE) {
                consume();
                continue;
            }
            if (peek()->type == T_RPAREN) {
                consume();
                break;
            }
            if (peek()->type == T_EOF) in.incomplete = true;
            syntax_error("expected \")\" after a pattern");
            return NULL;
        }
        skip_newlines();
        if (peek()->type != T_DSEMI && !is_word("esac")) {
            item->body = parse_list();
            if (in.error || in.incomplete) return NULL;
        }
        *tail = item;
        tail = &item->next;
        skip_newlines();
        if (peek()->type == T_DSEMI) {
            consume();
        } else if (!is_word("esac")) {
            if (peek()->type == T_EOF) in.incomplete = true;
            syntax_error("expected \";;\" or \"esac\"");
            return NULL;
        }
    }
}

/* A command, with any redirections after a compound one. */
static struct node *parse_command(void) {
    struct node *n = NULL;
    struct token *t = peek();
    if (t->type == T_LPAREN) {
        consume();
        n = new_node(N_SUBSHELL, in.line);
        skip_newlines();
        n->a = parse_list();
        if (in.error || in.incomplete) return NULL;
        skip_newlines();
        if (peek()->type != T_RPAREN) {
            if (peek()->type == T_EOF) in.incomplete = true;
            syntax_error("expected \")\"");
            return NULL;
        }
        consume();
    } else if (t->type == T_WORD && !t->quoted) {
        if (strcmp(t->text, "if") == 0) n = parse_if();
        else if (strcmp(t->text, "while") == 0) n = parse_loop(N_WHILE);
        else if (strcmp(t->text, "until") == 0) n = parse_loop(N_UNTIL);
        else if (strcmp(t->text, "for") == 0) n = parse_for();
        else if (strcmp(t->text, "case") == 0) n = parse_case();
        else if (strcmp(t->text, "{") == 0) {
            consume();
            n = new_node(N_GROUP, in.line);
            if ((n->a = parse_compound_list("}", NULL, NULL)) == NULL) return NULL;
            consume();
        } else if (is_reserved(t->text) && strcmp(t->text, "!") != 0) {
            char message[64];
            snprintf(message, sizeof(message), "\"%s\" was not expected here", t->text);
            syntax_error(message);
            return NULL;
        } else {
            return parse_simple();
        }
        if (n == NULL) return NULL;
    } else {
        return parse_simple();
    }
    while (parse_redirect(&n->redirects)) { }
    return in.error || in.incomplete ? NULL : n;
}

/* What was typed from `start` to the token that comes now, on one line. */
static char *typed_text(size_t start) {
    peek();
    size_t end = token_start;
    if (in.error || in.incomplete || end < start || end > in.buffer.length) return NULL;
    while (end > start && isspace((unsigned char)in.buffer.s[end - 1])) end--;
    char *text = arena_strndup(in.buffer.s + start, end - start < 200 ? end - start : 200);
    for (char *p = text; *p; p++) if (*p == '\n') *p = ' ';
    return text;
}

static struct node *parse_pipeline(void) {
    bool negate = false;
    peek();
    size_t start = token_start;
    while (is_word("!")) {
        consume();
        negate = !negate;
    }
    struct node *first = parse_command();
    if (first == NULL) {
        if (!in.error && !in.incomplete) {
            if (negate || peek()->type == T_PIPE) syntax_error("a command is missing");
        }
        return NULL;
    }
    struct node *n = first;
    if (peek()->type == T_PIPE) {
        n = new_node(N_PIPELINE, first->line);
        int room = 4;
        n->stages = arena_alloc(sizeof(struct node *) * (size_t)room);
        n->stages[n->stage_count++] = first;
        while (peek()->type == T_PIPE) {
            consume();
            skip_newlines();
            struct node *next = parse_command();
            if (next == NULL) {
                if (peek()->type == T_EOF) in.incomplete = true;
                syntax_error("a command is missing after \"|\"");
                return NULL;
            }
            if (n->stage_count == room) {
                room *= 2;
                struct node **bigger = arena_alloc(sizeof(struct node *) * (size_t)room);
                memcpy(bigger, n->stages, sizeof(struct node *) * (size_t)n->stage_count);
                n->stages = bigger;
            }
            n->stages[n->stage_count++] = next;
        }
    }
    n->text = typed_text(start);
    if (negate) {
        struct node *not = new_node(N_NOT, n->line);
        not->a = n;
        not->text = n->text;
        n = not;
    }
    return n;
}

static struct node *parse_and_or(void) {
    peek();
    size_t start = token_start;
    struct node *left = parse_pipeline();
    if (left == NULL) return NULL;
    for (;;) {
        enum token_type type = peek()->type;
        if (type != T_AND && type != T_OR) return left;
        consume();
        skip_newlines();
        struct node *right = parse_pipeline();
        if (right == NULL) {
            if (peek()->type == T_EOF) in.incomplete = true;
            syntax_error(type == T_AND ? "a command is missing after \"&&\"" : "a command is missing after \"||\"");
            return NULL;
        }
        struct node *n = new_node(type == T_AND ? N_AND : N_OR, left->line);
        n->a = left;
        n->b = right;
        n->text = typed_text(start);
        left = n;
    }
}

/* Commands separated by ; & and newlines, up to a word that ends a
   compound command, a ')' or ";;", or the end. */
static struct node *parse_list(void) {
    struct node *list = NULL;
    for (;;) {
        skip_newlines();
        if (ends_list()) break;
        struct node *n = parse_and_or();
        if (n == NULL) {
            if (!in.error && !in.incomplete) syntax_error("unexpected text");
            return NULL;
        }
        enum token_type separator = peek()->type;
        if (separator == T_AMP) {
            struct node *bg = new_node(N_BACKGROUND, n->line);
            bg->a = n;
            n = bg;
        }
        if (separator == T_AMP || separator == T_SEMI || separator == T_NEWLINE) consume();
        if (list == NULL) {
            list = n;
        } else {
            struct node *both = new_node(N_LIST, n->line);
            both->a = list;
            both->b = n;
            list = both;
        }
        if (separator != T_AMP && separator != T_SEMI && separator != T_NEWLINE) break;
    }
    return list;
}

/* One complete command: an and-or list up to the end of its line. NULL
   with in.incomplete if more input is needed, or with in.error. */
static struct node *parse_complete_command(void) {
    struct node *list = NULL;
    skip_newlines();
    if (peek()->type == T_EOF) return NULL;
    for (;;) {
        struct node *n = parse_and_or();
        if (n == NULL) {
            if (!in.error && !in.incomplete) {
                if (peek()->type == T_EOF) return list;
                syntax_error(peek()->type == T_WORD ? "unexpected word" : "unexpected operator");
            }
            return NULL;
        }
        enum token_type separator = peek()->type;
        if (separator == T_AMP) {
            struct node *bg = new_node(N_BACKGROUND, n->line);
            bg->a = n;
            n = bg;
        }
        if (list == NULL) {
            list = n;
        } else {
            struct node *both = new_node(N_LIST, n->line);
            both->a = list;
            both->b = n;
            list = both;
        }
        if (separator == T_AMP || separator == T_SEMI) {
            consume();
            if (peek()->type == T_NEWLINE) {
                consume();
                return list;
            }
            if (peek()->type == T_EOF) return list;
            continue;
        }
        if (separator == T_NEWLINE) {
            consume();
            return list;
        }
        if (separator == T_EOF) return list;
        syntax_error(separator == T_RPAREN ? "unexpected \")\"" : "unexpected operator");
        return NULL;
    }
}

/* ---- Variables ---- */

struct var {
    char *name, *value;
    bool exported;
};

static struct var *vars;
static int var_count, var_room;

static struct var *find_var(const char *name, size_t n) {
    for (int i = 0; i < var_count; i++) {
        if (strlen(vars[i].name) == n && memcmp(vars[i].name, name, n) == 0) return &vars[i];
    }
    return NULL;
}

static const char *get_var(const char *name) {
    struct var *v = find_var(name, strlen(name));
    return v ? v->value : NULL;
}

static void set_var(const char *name, const char *value, bool export) {
    struct var *v = find_var(name, strlen(name));
    if (v == NULL) {
        if (var_count == var_room) {
            var_room = var_room ? var_room * 2 : 32;
            struct var *bigger = realloc(vars, sizeof(struct var) * (size_t)var_room);
            if (bigger == NULL) out_of_memory();
            vars = bigger;
        }
        v = &vars[var_count++];
        v->name = xstrdup(name);
        v->value = NULL;
        v->exported = false;
    }
    if (value) {
        char *copy = xstrdup(value);
        free(v->value);
        v->value = copy;
    }
    if (export) v->exported = true;
}

static void unset_var(const char *name) {
    struct var *v = find_var(name, strlen(name));
    if (v == NULL) return;
    free(v->name);
    free(v->value);
    *v = vars[--var_count];
}

/* "NAME=value" strings of the exported variables, for execve. */
static char **make_environment(void) {
    char **env = xmalloc(sizeof(char *) * (size_t)(var_count + 1));
    int n = 0;
    for (int i = 0; i < var_count; i++) {
        if (!vars[i].exported || vars[i].value == NULL) continue;
        size_t a = strlen(vars[i].name), b = strlen(vars[i].value);
        env[n] = xmalloc(a + b + 2);
        memcpy(env[n], vars[i].name, a);
        env[n][a] = '=';
        memcpy(env[n] + a + 1, vars[i].value, b + 1);
        n++;
    }
    env[n] = NULL;
    return env;
}

/* ---- Shell state ---- */

static char **positional;           /* $1 ... */
static int positional_count;
static char *script_name = "sh";    /* $0 */
static int last_status;             /* $? */
static pid_t last_background;       /* $! */
static volatile sig_atomic_t interrupted;   /* Ctrl+C or Ctrl+Z: give up the whole line */
static bool cannot_stop;            /* in $(...): Ctrl+Z would stop the shell with it */
static bool interactive;
static bool option_errexit, option_trace;
static int condition_depth;         /* inside if/while conditions, && ||: no errexit */
static int loop_depth;
static int breaking, continuing;    /* break N / continue N still to do */
static bool returning;              /* return in a function or a sourced file */
static int function_depth, source_depth;
static bool in_child;               /* a forked subshell: exit ends it, not the user's shell */

struct function {
    char *name;
    struct node *body;
    struct function *next;
};
static struct function *functions;

static struct function *find_function(const char *name) {
    for (struct function *f = functions; f; f = f->next) if (strcmp(f->name, name) == 0) return f;
    return NULL;
}

static int run(struct node *n);
static int run_string(const char *text, const char *name);
static int substitution_status;     /* of the last $(...): "x=$(false)" fails */

/* ---- Expansion ---- */

/* A word being expanded: its characters, and for each, how it came:
   0 written unquoted (wildcards work), 1 quoted, 2 from an unquoted
   expansion (wildcards work, and it is split at blanks). A field break
   marker splits "$@" into words even inside quotes. */
#define FROM_TEXT   0
#define QUOTED      1
#define FROM_EXPAND 2
#define FIELD_BREAK 3

struct expansion {
    struct text chars;
    struct text kinds;
    bool forced;                    /* "" or "$x": a field even if empty */
};

static void put(struct expansion *e, char c, char kind) {
    text_char(&e->chars, c);
    text_char(&e->kinds, kind);
}

static void put_string(struct expansion *e, const char *s, char kind) {
    for (; *s; s++) put(e, *s, kind);
}

static bool expand_into(struct expansion *e, const char *p, const char *end, bool in_quotes);

/* Run `command` in a child and give what it printed, without the
   newlines at the end. */
static bool job_control;            /* below, with the jobs */
static void child_signals(void);

static char *command_output(const char *command) {
    int fds[2];
    if (pipe(fds) < 0) {
        perror("sh: pipe");
        return xstrdup("");
    }
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        perror("sh: fork");
        close(fds[0]);
        close(fds[1]);
        return xstrdup("");
    }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], 1);
        close(fds[1]);
        in_child = true;
        interactive = job_control = false;
        cannot_stop = true;
        child_signals();
        exit(run_string(command, script_name));
    }
    close(fds[1]);
    struct text out = { 0 };
    char buffer[1024];
    ssize_t n;
    while ((n = read(fds[0], buffer, sizeof(buffer))) != 0) {
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        text_add(&out, buffer, (size_t)n);
    }
    close(fds[0]);
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
    last_status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    substitution_status = last_status;
    while (out.length > 0 && out.s[out.length - 1] == '\n') out.s[--out.length] = '\0';
    return out.s ? out.s : xstrdup("");
}

/* ---- Arithmetic: $(( )) ---- */

struct arith {
    const char *p;
    bool error;
};

static long arith_expression(struct arith *a);

static void arith_space(struct arith *a) {
    while (isspace((unsigned char)*a->p)) a->p++;
}

static bool arith_take(struct arith *a, const char *op) {
    arith_space(a);
    size_t n = strlen(op);
    if (strncmp(a->p, op, n) != 0) return false;
    /* "<" must not take the start of "<=" or "<<", and so on. */
    char next = a->p[n];
    if (n == 1 && (next == '=' || (next == op[0] && strchr("<>&|", op[0])))) return false;
    if (n == 2 && op[1] != '=' && next == '=') return false;
    a->p += n;
    return true;
}

static long var_number(const char *name, size_t n) {
    struct var *v = find_var(name, n);
    if (v == NULL || v->value == NULL) return 0;
    return strtol(v->value, NULL, 0);
}

static long arith_primary(struct arith *a) {
    arith_space(a);
    if (arith_take(a, "(")) {
        long v = arith_expression(a);
        if (!arith_take(a, ")")) a->error = true;
        return v;
    }
    if (arith_take(a, "-")) return -arith_primary(a);
    if (arith_take(a, "+")) return arith_primary(a);
    if (arith_take(a, "!")) return !arith_primary(a);
    if (arith_take(a, "~")) return ~arith_primary(a);
    if (isdigit((unsigned char)*a->p)) {
        char *end;
        long v = strtol(a->p, &end, 0);
        a->p = end;
        return v;
    }
    if (isalpha((unsigned char)*a->p) || *a->p == '_') {
        const char *name = a->p;
        while (isalnum((unsigned char)*a->p) || *a->p == '_') a->p++;
        size_t n = (size_t)(a->p - name);
        /* Assignments: = += -= *= /= */
        arith_space(a);
        const char *ops[] = { "+=", "-=", "*=", "/=", "%=", "=" };
        for (int i = 0; i < 6; i++) {
            if (strncmp(a->p, ops[i], strlen(ops[i])) == 0 && !(i == 5 && a->p[1] == '=')) {
                a->p += strlen(ops[i]);
                long right = arith_expression(a), v = var_number(name, n);
                switch (i) {
                case 0: v += right; break;
                case 1: v -= right; break;
                case 2: v *= right; break;
                case 3: if (right == 0) { a->error = true; return 0; } v /= right; break;
                case 4: if (right == 0) { a->error = true; return 0; } v %= right; break;
                default: v = right; break;
                }
                char text[32], nm[256];
                snprintf(text, sizeof(text), "%ld", v);
                if (n >= sizeof(nm)) n = sizeof(nm) - 1;
                memcpy(nm, name, n);
                nm[n] = '\0';
                set_var(nm, text, false);
                return v;
            }
        }
        return var_number(name, n);
    }
    a->error = true;
    return 0;
}

static long arith_binary(struct arith *a, int level);

/* Levels, loosest first: || && | ^ & == != < <= > >= << >> + - * / % */
static long arith_binary(struct arith *a, int level) {
    if (level == 10) return arith_primary(a);
    long v = arith_binary(a, level + 1);
    for (;;) {
        long r;
        if (level == 0 && arith_take(a, "||")) { r = arith_binary(a, 1); v = v || r; }
        else if (level == 1 && arith_take(a, "&&")) { r = arith_binary(a, 2); v = v && r; }
        else if (level == 2 && arith_take(a, "|")) v |= arith_binary(a, 3);
        else if (level == 3 && arith_take(a, "^")) v ^= arith_binary(a, 4);
        else if (level == 4 && arith_take(a, "&")) v &= arith_binary(a, 5);
        else if (level == 5 && arith_take(a, "==")) v = v == arith_binary(a, 6);
        else if (level == 5 && arith_take(a, "!=")) v = v != arith_binary(a, 6);
        else if (level == 6 && arith_take(a, "<=")) v = v <= arith_binary(a, 7);
        else if (level == 6 && arith_take(a, ">=")) v = v >= arith_binary(a, 7);
        else if (level == 6 && arith_take(a, "<")) v = v < arith_binary(a, 7);
        else if (level == 6 && arith_take(a, ">")) v = v > arith_binary(a, 7);
        else if (level == 7 && arith_take(a, "<<")) v = (long)((unsigned long)v << (arith_binary(a, 8) & 63));
        else if (level == 7 && arith_take(a, ">>")) v >>= arith_binary(a, 8) & 63;
        else if (level == 8 && arith_take(a, "+")) v = (long)((unsigned long)v + (unsigned long)arith_binary(a, 9));
        else if (level == 8 && arith_take(a, "-")) v = (long)((unsigned long)v - (unsigned long)arith_binary(a, 9));
        else if (level == 9 && arith_take(a, "*")) v = (long)((unsigned long)v * (unsigned long)arith_binary(a, 10));
        else if (level == 9 && (arith_take(a, "/") || arith_take(a, "%"))) {
            bool divide = a->p[-1] == '/';
            r = arith_binary(a, 10);
            if (r == 0 || (r == -1 && v == LONG_MIN)) {
                a->error = true;
                return 0;
            }
            v = divide ? v / r : v % r;
        } else {
            return v;
        }
    }
}

static long arith_expression(struct arith *a) {
    long v = arith_binary(a, 0);
    if (arith_take(a, "?")) {
        long yes = arith_expression(a);
        if (!arith_take(a, ":")) a->error = true;
        long no = arith_expression(a);
        return v ? yes : no;
    }
    return v;
}

/* ---- Parameters ---- */

static void put_positional(struct expansion *e, bool in_quotes, bool at) {
    char separator = ' ';
    const char *ifs = get_var("IFS");
    if (ifs) separator = *ifs;
    for (int i = 0; i < positional_count; i++) {
        if (i > 0) {
            if (in_quotes && at) put(e, ' ', FIELD_BREAK);
            else if (separator) put(e, separator, in_quotes ? QUOTED : FROM_EXPAND);
        }
        put_string(e, positional[i], in_quotes ? QUOTED : FROM_EXPAND);
    }
    if (in_quotes && (positional_count > 0 || !at)) e->forced = true;
}

/* The value of a special or named parameter; NULL if unset. *owned is
   set if the caller must free it. */
static const char *parameter(const char *name, size_t n, char *small, size_t small_size) {
    if (n == 1) {
        switch (name[0]) {
        case '?': snprintf(small, small_size, "%d", last_status); return small;
        case '$': snprintf(small, small_size, "%d", getpid()); return small;
        case '!':
            if (last_background == 0) return NULL;
            snprintf(small, small_size, "%d", last_background);
            return small;
        case '#': snprintf(small, small_size, "%d", positional_count); return small;
        case '0': return script_name;
        case '-': snprintf(small, small_size, "%s%s%s", option_errexit ? "e" : "", option_trace ? "x" : "",
                           interactive ? "i" : ""); return small;
        }
    }
    if (isdigit((unsigned char)name[0])) {
        int i = 0;
        for (size_t k = 0; k < n; k++) i = i * 10 + (name[k] - '0');
        return i >= 1 && i <= positional_count ? positional[i - 1] : NULL;
    }
    struct var *v = find_var(name, n);
    return v ? v->value : NULL;
}

/* Remove the shortest or longest prefix or suffix that fits a pattern. */
static char *trim(const char *value, const char *pattern, bool suffix, bool longest) {
    size_t n = strlen(value);
    char *copy = xstrdup(value);
    if (!suffix) {
        for (size_t k = 0; k <= n; k++) {
            size_t cut = longest ? n - k : k;
            char saved = copy[cut];
            copy[cut] = '\0';
            bool fits = fnmatch(pattern, copy, 0) == 0;
            copy[cut] = saved;
            if (fits) {
                memmove(copy, copy + cut, n - cut + 1);
                return copy;
            }
        }
    } else {
        for (size_t k = 0; k <= n; k++) {
            size_t start = longest ? k : n - k;
            if (fnmatch(pattern, value + start, 0) == 0) {
                copy[start] = '\0';
                return copy;
            }
        }
    }
    return copy;
}

/* Expand a word fully to one string (no splitting or wildcards), as for
   assignments, patterns and redirections. */
static char *expand_string(const char *word, bool *quoted_out) {
    struct expansion e = { 0 };
    expand_into(&e, word, word + strlen(word), false);
    if (quoted_out) {
        *quoted_out = false;
        for (size_t i = 0; i < e.kinds.length; i++) if (e.kinds.s[i] == QUOTED) *quoted_out = true;
    }
    free(e.kinds.s);
    return e.chars.s ? e.chars.s : xstrdup("");
}

/* For case and ${x#pattern}: the expanded word as a pattern, with its
   quoted wildcards escaped by '\'. */
static char *expand_pattern(const char *word) {
    struct expansion e = { 0 };
    expand_into(&e, word, word + strlen(word), false);
    struct text out = { 0 };
    for (size_t i = 0; i < e.chars.length; i++) {
        char c = e.chars.s[i];
        if (e.kinds.s[i] == QUOTED && strchr("*?[]\\", c)) text_char(&out, '\\');
        text_char(&out, c);
    }
    free(e.chars.s);
    free(e.kinds.s);
    return out.s ? out.s : xstrdup("");
}

/* ${...}: p is past the '{', end at its '}'. */
static bool expand_braces(struct expansion *e, const char *p, const char *end, bool in_quotes) {
    bool length_of = false;
    if (*p == '#' && p + 1 < end) {
        length_of = true;
        p++;
    }
    const char *name = p;
    if (isdigit((unsigned char)*p)) while (p < end && isdigit((unsigned char)*p)) p++;
    else if (strchr("?$!#@*0-", *p) && p < end) p++;
    else while (p < end && (isalnum((unsigned char)*p) || *p == '_')) p++;
    size_t n = (size_t)(p - name);
    if (n == 0) {
        fprintf(stderr, "sh: bad substitution\n");
        return false;
    }
    char small[64];
    bool all = n == 1 && (*name == '@' || *name == '*');
    const char *value = all ? (positional_count ? "" : NULL) : parameter(name, n, small, sizeof(small));
    char kind = in_quotes ? QUOTED : FROM_EXPAND;
    if (length_of) {
        char number[32];
        snprintf(number, sizeof(number), "%zu", all ? (size_t)positional_count : value ? strlen(value) : 0);
        put_string(e, number, kind);
        return true;
    }
    if (p == end) {
        if (all) put_positional(e, in_quotes, *name == '@');
        else if (value) put_string(e, value, kind);
        if (in_quotes) e->forced = true;
        return true;
    }
    /* An operator: - = + ? (with ':' for "or empty"), # ## % %%. */
    bool colon = *p == ':';
    if (colon) p++;
    char op = *p++;
    bool twice = (op == '#' || op == '%') && p < end && *p == op;
    if (twice) p++;
    char *word = arena_strndup(p, (size_t)(end - p));
    bool missing = value == NULL || (colon && value[0] == '\0');
    switch (op) {
    case '-':
        if (missing) return expand_into(e, word, word + strlen(word), in_quotes);
        break;
    case '=':
        if (missing) {
            char *v = expand_string(word, NULL);
            char nm[256];
            if (n >= sizeof(nm) || !valid_name(name, n)) {
                free(v);
                fprintf(stderr, "sh: cannot assign to that\n");
                return false;
            }
            memcpy(nm, name, n);
            nm[n] = '\0';
            set_var(nm, v, false);
            put_string(e, v, kind);
            free(v);
            if (in_quotes) e->forced = true;
            return true;
        }
        break;
    case '+':
        if (!missing) return expand_into(e, word, word + strlen(word), in_quotes);
        if (in_quotes) e->forced = true;
        return true;
    case '?':
        if (missing) {
            char *v = expand_string(word, NULL);
            fprintf(stderr, "sh: %.*s: %s\n", (int)n, name, v[0] ? v : "not set");
            free(v);
            if (!interactive) exit(1);          /* a script stops here */
            return false;
        }
        break;
    case '#': case '%': {
        char *pattern = expand_pattern(word);
        char *cut = trim(value ? value : "", pattern, op == '%', twice);
        put_string(e, cut, kind);
        free(pattern);
        free(cut);
        if (in_quotes) e->forced = true;
        return true;
    }
    default:
        fprintf(stderr, "sh: bad substitution\n");
        return false;
    }
    if (all) put_positional(e, in_quotes, *name == '@');
    else if (value) put_string(e, value, kind);
    if (in_quotes) e->forced = true;
    return true;
}

/* Find the end of a $( ), ${ } or ` ` starting at p (at its opener). */
static const char *find_close(const char *p, const char *end) {
    char open = *p, close = open == '(' ? ')' : open == '{' ? '}' : '`';
    int depth = 1;
    for (p++; p < end; p++) {
        if (*p == '\\' && p + 1 < end) {
            p++;
        } else if (*p == '\'' && open != '`') {
            while (++p < end && *p != '\'') { }
        } else if (*p == '"' && open != '`') {
            while (++p < end && *p != '"') if (*p == '\\') p++;
        } else if (*p == close && open != close) {
            if (--depth == 0) return p;
        } else if (*p == close) {
            return p;
        } else if (*p == open) {
            depth++;
        }
    }
    return NULL;
}

/* Expand the text from p to end into e. False on an error (a bad
   substitution, or ${x?message}), which the command fails with. */
static bool expand_into(struct expansion *e, const char *p, const char *end, bool in_quotes) {
    /* ~ or ~/... at the start of a word is $HOME. */
    if (!in_quotes && p < end && *p == '~' && (p + 1 == end || p[1] == '/')) {
        const char *home = get_var("HOME");
        put_string(e, home ? home : "/", QUOTED);
        p++;
    }
    while (p < end) {
        char c = *p;
        if (c == '\'' && !in_quotes) {
            const char *close = memchr(p + 1, '\'', (size_t)(end - p - 1));
            if (close == NULL) close = end;
            for (const char *q = p + 1; q < close; q++) put(e, *q, QUOTED);
            e->forced = true;
            p = close + 1;
            continue;
        }
        if (c == '"' && !in_quotes) {
            const char *q = p + 1;
            while (q < end && *q != '"') {
                if (*q == '\\' && q + 1 < end) q += 2;
                else if (*q == '$' && q + 1 < end && (q[1] == '(' || q[1] == '{')) {
                    const char *close = find_close(q + 1, end);
                    q = close ? close + 1 : end;
                } else if (*q == '`') {
                    const char *close = find_close(q, end);
                    q = close ? close + 1 : end;
                } else {
                    q++;
                }
            }
            if (!expand_into(e, p + 1, q, true)) return false;
            e->forced = true;
            p = q < end ? q + 1 : end;
            continue;
        }
        if (c == '\\' && p + 1 < end) {
            char next = p[1];
            if (in_quotes && !strchr("$`\"\\\n", next)) {
                put(e, '\\', QUOTED);           /* "\a" keeps its backslash */
                p++;
                continue;
            }
            if (next != '\n') put(e, next, QUOTED);
            p += 2;
            continue;
        }
        if (c == '`' || (c == '$' && p + 1 < end && p[1] == '(')) {
            bool arithmetic = c == '$' && p + 2 < end && p[2] == '(';
            const char *open = c == '`' ? p : p + 1;
            const char *close = find_close(open, end);
            if (close == NULL) {
                fprintf(stderr, "sh: missing \")\"\n");
                return false;
            }
            char *inner = arena_strndup(open + 1, (size_t)(close - open - 1));
            if (arithmetic && inner[0] == '(' && close - open >= 3 && close[-1] == ')') {
                /* $(( expr )): expand $ in it first, then work it out. */
                inner[strlen(inner) - 1] = '\0';
                char *text = expand_string(inner + 1, NULL);
                struct arith a = { text, false };
                long v = arith_expression(&a);
                arith_space(&a);
                if (a.error || *a.p) {
                    fprintf(stderr, "sh: bad arithmetic: %s\n", text);
                    free(text);
                    return false;
                }
                free(text);
                char number[32];
                snprintf(number, sizeof(number), "%ld", v);
                put_string(e, number, in_quotes ? QUOTED : FROM_EXPAND);
            } else {
                char *output = command_output(inner);
                put_string(e, output, in_quotes ? QUOTED : FROM_EXPAND);
                free(output);
            }
            if (in_quotes) e->forced = true;
            p = close + 1;
            continue;
        }
        if (c == '$' && p + 1 < end) {
            const char *q = p + 1;
            if (*q == '{') {
                const char *close = find_close(q, end);
                if (close == NULL) {
                    fprintf(stderr, "sh: missing \"}\"\n");
                    return false;
                }
                if (!expand_braces(e, q + 1, close, in_quotes)) return false;
                p = close + 1;
                continue;
            }
            if (*q == '@' || *q == '*') {
                put_positional(e, in_quotes, *q == '@');
                p = q + 1;
                continue;
            }
            const char *name = q;
            if (strchr("?$!#0-", *q) || isdigit((unsigned char)*q)) q++;
            else while (q < end && (isalnum((unsigned char)*q) || *q == '_')) q++;
            if (q == name) {
                put(e, '$', in_quotes ? QUOTED : FROM_TEXT);   /* a lone '$' */
                p++;
                continue;
            }
            char small[64];
            const char *value = parameter(name, (size_t)(q - name), small, sizeof(small));
            if (value) put_string(e, value, in_quotes ? QUOTED : FROM_EXPAND);
            if (in_quotes) e->forced = true;
            p = q;
            continue;
        }
        put(e, c, in_quotes ? QUOTED : FROM_TEXT);
        p++;
    }
    return true;
}

/* ---- Fields and wildcards ---- */

struct fields {
    char **list;
    int count, room;
};

static void add_field(struct fields *f, char *s) {
    if (f->count + 1 >= f->room) {
        f->room = f->room ? f->room * 2 : 16;
        char **bigger = realloc(f->list, sizeof(char *) * (size_t)f->room);
        if (bigger == NULL) out_of_memory();
        f->list = bigger;
    }
    f->list[f->count++] = s;
    f->list[f->count] = NULL;
}

static void free_fields(struct fields *f) {
    for (int i = 0; i < f->count; i++) free(f->list[i]);
    free(f->list);
    f->list = NULL;
    f->count = f->room = 0;
}

static int compare_strings(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Match the pattern's parts one directory at a time. */
static void glob_walk(const char *dir, const char *rest, struct fields *out) {
    while (*rest == '/') rest++;
    const char *slash = strchr(rest, '/');
    size_t n = slash ? (size_t)(slash - rest) : strlen(rest);
    char part[256];
    if (n >= sizeof(part)) return;
    memcpy(part, rest, n);
    part[n] = '\0';
    bool wild = strpbrk(part, "*?[") != NULL;
    if (!wild) {
        /* A plain name: it must be there. */
        char path[1024], unescaped[256];
        size_t u = 0;
        for (const char *p = part; *p && u + 1 < sizeof(unescaped); p++) {
            if (*p == '\\' && p[1]) p++;
            unescaped[u++] = *p;
        }
        unescaped[u] = '\0';
        snprintf(path, sizeof(path), "%s%s%s", dir, dir[0] && dir[strlen(dir) - 1] != '/' ? "/" : "", unescaped);
        struct stat st;
        if (slash == NULL) {
            if (lstat(path, &st) == 0) add_field(out, xstrdup(path));
        } else if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            glob_walk(path, slash, out);
        }
        return;
    }
    DIR *d = opendir(dir[0] ? dir : ".");
    if (d == NULL) return;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (fnmatch(part, entry->d_name, FNM_PERIOD) != 0) continue;
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        char path[1024];
        if (dir[0] == '\0') snprintf(path, sizeof(path), "%s", entry->d_name);
        else snprintf(path, sizeof(path), "%s%s%s", dir, dir[strlen(dir) - 1] == '/' ? "" : "/", entry->d_name);
        if (slash == NULL) {
            add_field(out, xstrdup(path));
        } else {
            struct stat st;
            if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) glob_walk(path, slash, out);
        }
    }
    closedir(d);
}

/* One finished field: wildcards if it has unquoted ones, else as it is. */
static void finish_field(struct fields *out, const char *chars, const char *kinds, size_t n) {
    bool wild = false;
    struct text pattern = { 0 }, plain = { 0 };
    for (size_t i = 0; i < n; i++) {
        char c = chars[i];
        bool quoted = kinds[i] == QUOTED;
        if (!quoted && strchr("*?[", c)) wild = true;
        if (quoted && strchr("*?[]\\", c)) text_char(&pattern, '\\');
        text_char(&pattern, c);
        text_char(&plain, c);
    }
    if (wild) {
        int before = out->count;
        const char *p = pattern.s;
        glob_walk(p[0] == '/' ? "/" : "", p, out);
        if (out->count > before) {
            qsort(out->list + before, (size_t)(out->count - before), sizeof(char *), compare_strings);
            free(pattern.s);
            free(plain.s);
            return;
        }
    }
    free(pattern.s);
    add_field(out, plain.s ? plain.s : xstrdup(""));
}

/* Expand words into fields: the arguments of a command. */
static bool expand_words(char **words, int count, struct fields *out) {
    const char *ifs = get_var("IFS");
    if (ifs == NULL) ifs = " \t\n";
    for (int w = 0; w < count; w++) {
        struct expansion e = { 0 };
        if (!expand_into(&e, words[w], words[w] + strlen(words[w]), false)) {
            free(e.chars.s);
            free(e.kinds.s);
            return false;
        }
        /* Split at blanks that came from expansions, and at "$@" breaks. */
        if (e.chars.s == NULL) {
            if (e.forced) add_field(out, xstrdup(""));
            continue;
        }
        size_t start = 0, n = e.chars.length;
        bool field_has_text = false;
        for (size_t i = 0; i <= n; i++) {
            bool split = i == n || e.kinds.s[i] == FIELD_BREAK ||
                         (e.kinds.s[i] == FROM_EXPAND && strchr(ifs, e.chars.s[i]) && e.chars.s[i]);
            if (!split) {
                field_has_text = true;
                continue;
            }
            bool keep = field_has_text || (i == n && start == 0 && e.forced) ||
                        (i < n && e.kinds.s[i] == FIELD_BREAK);
            if (keep) finish_field(out, e.chars.s + start, e.kinds.s + start, i - start);
            start = i + 1;
            field_has_text = false;
        }
        free(e.chars.s);
        free(e.kinds.s);
    }
    return true;
}

/* ---- Redirections ---- */

/* Where saved descriptors go while a builtin runs with redirections. */
#define SAVE_FD_BASE 20

struct saved_fd {
    int fd, copy;                   /* copy -1: fd was closed before */
};

struct saved {
    struct saved_fd list[16];
    int count;
};

static void save_fd(struct saved *s, int fd) {
    if (s == NULL || s->count == 16) return;
    for (int i = 0; i < s->count; i++) if (s->list[i].fd == fd) return;
    int copy = fcntl(fd, F_DUPFD, SAVE_FD_BASE);
    if (copy >= 0) fcntl(copy, F_SETFD, FD_CLOEXEC);
    s->list[s->count].fd = fd;
    s->list[s->count].copy = copy;
    s->count++;
}

static void restore_fds(struct saved *s) {
    for (int i = s->count - 1; i >= 0; i--) {
        if (s->list[i].copy >= 0) {
            dup2(s->list[i].copy, s->list[i].fd);
            close(s->list[i].copy);
        } else {
            close(s->list[i].fd);
        }
    }
    s->count = 0;
}

/* Put the redirections in place. With `saved`, the old descriptors are
   kept to be put back (for builtins); without, it is a child about to
   exec. False (with a message) if one fails. */
static bool apply_redirects(struct redirect *r, struct saved *saved) {
    for (; r; r = r->next) {
        int fd = -1;
        if (r->kind == R_HEREDOC) {
            char *body = r->expand ? NULL : xstrdup(r->word);
            if (body == NULL) {
                /* Expand $ and ` in it as if in double quotes, keeping its quotes. */
                struct expansion e = { 0 };
                const char *p = r->word, *end = p + strlen(p);
                const char *run_start = p;
                for (; p < end; p++) {
                    if (*p == '$' || *p == '`' || *p == '\\') {
                        for (const char *q = run_start; q < p; q++) put(&e, *q, QUOTED);
                        const char *stop = p + 1;
                        if (*p == '\\') stop = p + 2 <= end ? p + 2 : end;
                        else if (*p == '`') { const char *c = find_close(p, end); stop = c ? c + 1 : end; }
                        else if (p + 1 < end && (p[1] == '(' || p[1] == '{')) {
                            const char *c = find_close(p + 1, end);
                            stop = c ? c + 1 : end;
                        } else {
                            while (stop < end && (isalnum((unsigned char)*stop) || *stop == '_')) stop++;
                            if (stop == p + 1 && stop < end && strchr("?$!#@*0123456789-", *stop)) stop++;
                        }
                        if (*p == '\\' && (p + 1 >= end || !strchr("$`\\", p[1]))) {
                            put(&e, '\\', QUOTED);
                            run_start = p + 1;
                            continue;
                        }
                        if (!expand_into(&e, p, stop, true)) {
                            free(e.chars.s);
                            free(e.kinds.s);
                            return false;
                        }
                        p = stop - 1;
                        run_start = stop;
                    }
                }
                for (const char *q = run_start; q < end; q++) put(&e, *q, QUOTED);
                free(e.kinds.s);
                body = e.chars.s ? e.chars.s : xstrdup("");
            }
            /* The text goes through a pipe; a big one through a file. */
            size_t length = strlen(body);
            int fds[2];
            if (length < 60000 && pipe(fds) == 0) {
                write(fds[1], body, length);
                close(fds[1]);
                fd = fds[0];
            } else {
                char path[] = "/tmp/sh-heredocXXXXXX";
                fd = mkstemp(path);
                if (fd >= 0) {
                    write(fd, body, length);
                    lseek(fd, 0, SEEK_SET);
                    unlink(path);
                }
            }
            free(body);
            if (fd < 0) {
                perror("sh: here-document");
                return false;
            }
        } else {
            char *word = expand_string(r->word, NULL);
            if (r->kind == R_DUP_OUT || r->kind == R_DUP_IN) {
                save_fd(saved, r->fd);
                if (strcmp(word, "-") == 0) {
                    close(r->fd);
                    free(word);
                    continue;
                }
                char *end;
                long from = strtol(word, &end, 10);
                if (*end || end == word || from < 0) {
                    fprintf(stderr, "sh: %s: not a descriptor number\n", word);
                    free(word);
                    return false;
                }
                free(word);
                if (from != r->fd && dup2((int)from, r->fd) < 0) {
                    fprintf(stderr, "sh: %ld: %s\n", from, strerror(errno));
                    return false;
                }
                continue;
            }
            int flags = r->kind == R_IN ? O_RDONLY : r->kind == R_READ_WRITE ? O_RDWR | O_CREAT
                      : r->kind == R_OUT ? O_WRONLY | O_CREAT | O_TRUNC : O_WRONLY | O_CREAT | O_APPEND;
            fd = open(word, flags, 0666);
            if (fd < 0) {
                fprintf(stderr, "sh: %s: %s\n", word, strerror(errno));
                free(word);
                return false;
            }
            free(word);
        }
        save_fd(saved, r->fd);
        if (fd != r->fd) {
            dup2(fd, r->fd);
            close(fd);
        }
    }
    return true;
}

/* ---- Jobs ----

   A job is a command that the shell started: its processes are one process
   group. On a terminal that knows about groups (a terminal window), the job in
   the foreground has the terminal: Ctrl+C and Ctrl+Z reach it and not the shell
   (job_control). On the text console, and in a script, every command stays in
   the shell's own group, and only & makes a job. */

#define JOBS_MAX 32

struct process {
    pid_t pid;
    bool done, stopped;
    int status;                     /* as waitpid gave it, when done or stopped */
};

struct job {
    bool used;
    pid_t group;                    /* 0: it is in the shell's own */
    struct process *processes;
    int count;
    char *command;                  /* as it was typed */
    bool changed;                   /* something to say before the next prompt */
    unsigned long turn;             /* when it last stopped or was started: the newest is "%+" */
    bool has_modes;
    struct termios modes;           /* how it had set the terminal when it stopped */
};

static struct job jobs[JOBS_MAX];   /* job N is jobs[N - 1] */
static unsigned long job_turn;

static bool job_control;
static int terminal_fd = -1;
static pid_t shell_group, group_before;     /* ours, and the one that had the terminal before us */
static struct termios shell_modes;

/* How the last processes that nobody asked for yet ended, for wait. */
static struct process ended[64];
static int ended_next;

static bool job_done(const struct job *j) {
    for (int i = 0; i < j->count; i++) if (!j->processes[i].done) return false;
    return true;
}

/* Stopped: nothing in it runs, though it is not done. */
static bool job_stopped(const struct job *j) {
    bool stopped = false;
    for (int i = 0; i < j->count; i++) {
        if (j->processes[i].stopped) stopped = true;
        else if (!j->processes[i].done) return false;
    }
    return stopped;
}

static void job_forget(struct job *j) {
    j->used = false;                /* first: the SIGHUP handler looks at it */
    for (int i = 0; i < j->count; i++) if (j->processes[i].done) ended[ended_next++ % 64] = j->processes[i];
    free(j->processes);
    free(j->command);
    memset(j, 0, sizeof(*j));
}

/* waitpid said this about a child of ours. */
static void note_child(pid_t pid, int status) {
    for (int k = 0; k < JOBS_MAX; k++) {
        struct job *j = &jobs[k];
        for (int i = 0; j->used && i < j->count; i++) {
            struct process *p = &j->processes[i];
            if (p->pid != pid || p->done) continue;
            bool was_stopped = job_stopped(j);
            p->stopped = WIFSTOPPED(status);
            p->done = !p->stopped && !WIFCONTINUED(status);
            p->status = status;
            if (job_done(j) || (!was_stopped && job_stopped(j))) {
                j->changed = true;
                j->turn = ++job_turn;
            }
            return;
        }
    }
    if (!WIFSTOPPED(status) && !WIFCONTINUED(status)) {
        ended[ended_next++ % 64] = (struct process){ .pid = pid, .done = true, .status = status };
    }
}

/* What happened to our children meanwhile, without waiting for more. */
static void check_jobs(void) {
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED)) > 0) note_child(pid, status);
}

/* A new job, with no processes yet; NULL if there are too many. */
static struct job *job_new(const char *command) {
    for (int pass = 0; pass < 2; pass++) {
        for (int k = 0; k < JOBS_MAX; k++) {
            struct job *j = &jobs[k];
            if (j->used) continue;
            memset(j, 0, sizeof(*j));
            j->command = xstrdup(command ? command : "?");
            j->turn = ++job_turn;
            j->used = true;
            return j;
        }
        check_jobs();
        for (int k = 0; k < JOBS_MAX; k++) if (jobs[k].used && job_done(&jobs[k])) job_forget(&jobs[k]);
    }
    return NULL;
}

/* The newest job, but for `but`; stopped ones come before those that run. */
static struct job *newest_job(const struct job *but) {
    struct job *best = NULL;
    for (int k = 0; k < JOBS_MAX; k++) {
        struct job *j = &jobs[k];
        if (!j->used || j == but || job_done(j)) continue;
        if (best == NULL || job_stopped(j) > job_stopped(best) ||
            (job_stopped(j) == job_stopped(best) && j->turn > best->turn)) best = j;
    }
    return best;
}

static void print_job(const struct job *j, bool with_pids, FILE *to) {
    const struct job *current = newest_job(NULL);
    char state[32] = "Running";
    int last = j->count ? j->processes[j->count - 1].status : 0;
    if (job_done(j)) {
        if (WIFSIGNALED(last)) snprintf(state, sizeof(state), "%s", strsignal(WTERMSIG(last)));
        else if (WEXITSTATUS(last)) snprintf(state, sizeof(state), "Exit %d", WEXITSTATUS(last));
        else snprintf(state, sizeof(state), "Done");
    } else if (job_stopped(j)) {
        snprintf(state, sizeof(state), "Stopped");
    }
    char mark = j == current ? '+' : j == newest_job(current) ? '-' : ' ';
    fprintf(to, "[%d]%c ", (int)(j - jobs) + 1, mark);
    if (with_pids) fprintf(to, "%d ", j->count ? j->processes[0].pid : 0);
    fprintf(to, " %-10s %s\n", state, j->command);
}

/* Before a prompt: say which jobs ended or stopped since the last one. */
static void report_jobs(void) {
    check_jobs();
    for (int k = 0; k < JOBS_MAX; k++) {
        struct job *j = &jobs[k];
        if (!j->used) continue;
        if (j->changed) print_job(j, false, stderr);
        j->changed = false;
        if (job_done(j)) job_forget(j);
    }
}

/* The terminal is ours again, in the state that we left it. */
static void take_terminal(void) {
    tcsetpgrp(terminal_fd, shell_group);
}

/* Give a job SIGCONT, in case it is stopped. */
static void continue_job(struct job *j) {
    for (int i = 0; i < j->count; i++) j->processes[i].stopped = false;
    j->changed = false;
    j->turn = ++job_turn;
    if (j->group > 0) {
        kill(-j->group, SIGCONT);
    } else {
        for (int i = 0; i < j->count; i++) if (!j->processes[i].done) kill(j->processes[i].pid, SIGCONT);
    }
}

/* The terminal has gone, and so must we; but first our jobs hear of it. */
static void on_hangup(int sig) {
    for (int k = 0; k < JOBS_MAX; k++) {
        if (!jobs[k].used || jobs[k].group <= 0) continue;
        kill(-jobs[k].group, SIGHUP);
        kill(-jobs[k].group, SIGCONT);
    }
    signal(sig, SIG_DFL);
    raise(sig);                                 /* it comes when this handler returns */
}

/* However the shell ends: stopped jobs do not stay behind, and whoever had the
   terminal before gets it back. */
static void leave_jobs(void) {
    if (!job_control || in_child) return;
    for (int k = 0; k < JOBS_MAX; k++) {
        if (!jobs[k].used || jobs[k].group <= 0 || !job_stopped(&jobs[k])) continue;
        kill(-jobs[k].group, SIGHUP);
        kill(-jobs[k].group, SIGCONT);
    }
    if (group_before != shell_group) tcsetpgrp(terminal_fd, group_before);
}

/* Is standard input a terminal with process groups? Then use them. */
static void start_job_control(void) {
    pid_t front = tcgetpgrp(0);
    if (front < 0 || (terminal_fd = fcntl(0, F_DUPFD, SAVE_FD_BASE)) < 0) return;
    fcntl(terminal_fd, F_SETFD, FD_CLOEXEC);
    /* Started in the background: wait until someone brings us forward. */
    while (front >= 0 && front != getpgrp() && kill(0, SIGTTIN) == 0) front = tcgetpgrp(0);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
    setpgid(0, 0);                              /* fails for a session's leader, which has one */
    shell_group = getpgrp();
    group_before = front;
    if (shell_group != getpid() || tcsetpgrp(terminal_fd, shell_group) < 0) {
        close(terminal_fd);
        return;
    }
    tcgetattr(terminal_fd, &shell_modes);
    signal(SIGHUP, on_hangup);
    atexit(leave_jobs);
    job_control = true;
}

/* ---- Running commands ---- */

static int status_of(int wait_status) {
    if (WIFEXITED(wait_status)) return WEXITSTATUS(wait_status);
    if (WIFSIGNALED(wait_status)) {
        int sig = WTERMSIG(wait_status);
        if (sig != SIGINT && sig != SIGPIPE) fprintf(stderr, "%s\n", strsignal(sig));
        return 128 + sig;
    }
    return 1;
}

static int wait_for(pid_t pid) {
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return 127;
    }
    return status_of(status);
}

/* In a new child: signals back to normal (an interactive shell takes or
   ignores them itself, and ignored ones would stay ignored across exec). */
static void child_signals(void) {
    signal(SIGINT, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    signal(SIGTSTP, cannot_stop ? SIG_IGN : SIG_DFL);
    signal(SIGTTIN, SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    if (job_control) signal(SIGHUP, SIG_DFL);
}

/* A new child, which is (another) process of job `j`, or of none if that is
   NULL. With job control its group is the job's, and it has the terminal if the
   job is in the `front`. Both we and the child see to that, because either may
   be first. */
static pid_t fork_job(struct job *j, bool front) {
    struct process *more = j ? realloc(j->processes, sizeof(*more) * (size_t)(j->count + 1)) : NULL;
    if (j && more == NULL) out_of_memory();
    if (j) j->processes = more;
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        perror("sh: fork");
        return pid;
    }
    if (j && job_control) {
        pid_t group = j->group ? j->group : pid ? pid : getpid();
        setpgid(pid, group);
        if (front) tcsetpgrp(terminal_fd, group);   /* the child too: SIGTTOU is still ignored */
        if (pid > 0) j->group = group;
    }
    if (pid == 0) {
        child_signals();
        in_child = true;
        interactive = job_control = false;
    } else if (j) {
        j->processes[j->count++] = (struct process){ .pid = pid };
    }
    return pid;
}

static pid_t fork_child(void) {
    return fork_job(NULL, false);
}

/* Wait for a job in the foreground, until it is done or stopped. Its status is
   the last process's. Then the terminal is ours again. */
static int wait_for_job(struct job *j) {
    while (!job_done(j) && !job_stopped(j)) {
        int status;
        pid_t pid = waitpid(-j->group, &status, WUNTRACED);
        if (pid > 0) note_child(pid, status);
        else if (errno != EINTR) break;
    }
    struct termios modes;
    bool have_modes = tcgetattr(terminal_fd, &modes) == 0;
    take_terminal();
    if (job_stopped(j)) {
        j->modes = modes;
        j->has_modes = have_modes;
        tcsetattr(terminal_fd, TCSADRAIN, &shell_modes);
        print_job(j, false, stderr);
        j->changed = false;
        interrupted = 1;
        return 128 + WSTOPSIG(j->processes[j->count - 1].status);
    }
    int last = j->count ? j->processes[j->count - 1].status : 127 << 8;
    job_forget(j);
    if (WIFSIGNALED(last)) {
        /* It had no time to put the terminal back. */
        tcsetattr(terminal_fd, TCSADRAIN, &shell_modes);
        if (WTERMSIG(last) == SIGINT) interrupted = 1;
    } else if (have_modes) {
        shell_modes = modes;                    /* stty and the like: it stays */
    }
    return status_of(last);
}

/* Wait for one process of ours, as `wait PID` does. */
static int wait_for_pid(pid_t pid) {
    for (;;) {
        for (int k = 0; k < JOBS_MAX; k++) {
            struct job *j = &jobs[k];
            for (int i = 0; j->used && i < j->count; i++) {
                if (j->processes[i].pid != pid || !j->processes[i].done) continue;
                int status = j->processes[i].status;
                if (job_done(j)) job_forget(j);
                return status_of(status);
            }
        }
        for (int i = 0; i < 64; i++) if (ended[i].done && ended[i].pid == pid) return status_of(ended[i].status);
        int status;
        pid_t found = waitpid(pid, &status, 0);
        if (found > 0) note_child(found, status);
        else if (errno != EINTR) return 127;
        else if (interrupted) return 130;
    }
}

/* Where a command name leads: a path with '/', or the first in $PATH. */
static bool find_program(const char *name, char *path, size_t size) {
    if (strchr(name, '/')) {
        snprintf(path, size, "%s", name);
        return access(path, F_OK) == 0;
    }
    const char *search = get_var("PATH");
    if (search == NULL) search = "/bin";
    while (*search) {
        const char *colon = strchr(search, ':');
        size_t n = colon ? (size_t)(colon - search) : strlen(search);
        snprintf(path, size, "%.*s%s%s", (int)n, n ? search : ".", "/", name);
        struct stat st;
        if (stat(path, &st) == 0 && !S_ISDIR(st.st_mode)) return true;
        search += n + (colon != NULL);
    }
    return false;
}

/* In a child: become the program. Never returns. */
static void exec_program(char **argv) {
    char path[1024];
    if (!find_program(argv[0], path, sizeof(path))) {
        fprintf(stderr, "sh: %s: command not found\n", argv[0]);
        _exit(127);
    }
    char **env = make_environment();
    execve(path, argv, env);
    int error = errno;
    /* A text file without #!: run it as a script. */
    if (error == ENOEXEC) {
        int count = 0;
        while (argv[count]) count++;
        char **args = xmalloc(sizeof(char *) * (size_t)(count + 2));
        args[0] = "sh";
        args[1] = path;
        for (int i = 1; i <= count; i++) args[i + 1] = argv[i];
        execve("/bin/sh", args, env);
    }
    fprintf(stderr, "sh: %s: %s\n", argv[0], strerror(error));
    _exit(error == ENOENT ? 127 : 126);
}

/* Builtins. Each returns its status. */
typedef int (*builtin_fn)(int argc, char **argv);
static builtin_fn find_builtin(const char *name);

static void trace(char **argv) {
    if (!option_trace) return;
    fputs("+", stderr);
    for (char **a = argv; *a; a++) fprintf(stderr, " %s", *a);
    fputc('\n', stderr);
}

static int call_function(struct function *f, int argc, char **argv) {
    char **saved = positional;
    int saved_count = positional_count;
    positional = argv + 1;
    positional_count = argc - 1;
    function_depth++;
    int status = run(f->body);
    function_depth--;
    if (returning) {
        returning = false;
        status = last_status;
    }
    positional = saved;
    positional_count = saved_count;
    return status;
}

static bool is_assignment(const char *word) {
    const char *eq = strchr(word, '=');
    return eq && eq != word && valid_name(word, (size_t)(eq - word));
}

static int run_simple(struct node *n) {
    /* NAME=value words at the front. */
    int first = 0;
    while (first < n->word_count && is_assignment(n->words[first])) first++;
    struct fields f = { 0 };
    if (!expand_words(n->words + first, n->word_count - first, &f)) {
        free_fields(&f);
        return 1;
    }
    if (f.count == 0) {
        /* Only assignments (and maybe redirections): they stay in the shell. */
        substitution_status = 0;
        for (int i = 0; i < first; i++) {
            const char *eq = strchr(n->words[i], '=');
            char *value = expand_string(eq + 1, NULL);
            char *name = arena_strndup(n->words[i], (size_t)(eq - n->words[i]));
            set_var(name, value, false);
            free(value);
        }
        int status = substitution_status;
        if (n->redirects) {
            struct saved saved = { .count = 0 };
            if (!apply_redirects(n->redirects, &saved)) status = 1;
            restore_fds(&saved);
        }
        free_fields(&f);
        return status;
    }
    char **argv = f.list;
    int argc = f.count;
    trace(argv);

    /* "VAR=x command": VAR is set for the command only. */
    struct { char *name, *old; bool existed, exported; } temp[16];
    int temp_count = 0;
    for (int i = 0; i < first && temp_count < 16; i++) {
        const char *eq = strchr(n->words[i], '=');
        char *name = arena_strndup(n->words[i], (size_t)(eq - n->words[i]));
        struct var *v = find_var(name, strlen(name));
        temp[temp_count].name = name;
        temp[temp_count].existed = v != NULL;
        temp[temp_count].old = v && v->value ? xstrdup(v->value) : NULL;
        temp[temp_count].exported = v && v->exported;
        temp_count++;
        char *value = expand_string(eq + 1, NULL);
        set_var(name, value, true);
        free(value);
    }

    int status;
    if (strcmp(argv[0], "exec") == 0 && argc == 1) {
        status = apply_redirects(n->redirects, NULL) ? 0 : 1;   /* exec >file: for good */
        free_fields(&f);
        return status;
    }
    struct function *function = find_function(argv[0]);
    builtin_fn builtin = function ? NULL : find_builtin(argv[0]);
    if (function || builtin) {
        struct saved saved = { .count = 0 };
        if (!apply_redirects(n->redirects, &saved)) {
            status = 1;
        } else {
            status = function ? call_function(function, argc, argv) : builtin(argc, argv);
            fflush(stdout);
            fflush(stderr);
        }
        restore_fds(&saved);
    } else {
        struct job *job = job_control ? job_new(n->text) : NULL;
        pid_t pid = fork_job(job, true);
        if (pid == 0) {
            if (!apply_redirects(n->redirects, NULL)) _exit(1);
            exec_program(argv);
        }
        if (pid < 0 && job) job_forget(job);
        status = pid < 0 ? 127 : job ? wait_for_job(job) : wait_for(pid);
    }

    for (int i = temp_count - 1; i >= 0; i--) {
        if (temp[i].existed) {
            set_var(temp[i].name, temp[i].old ? temp[i].old : "", false);
            find_var(temp[i].name, strlen(temp[i].name))->exported = temp[i].exported;
        } else {
            unset_var(temp[i].name);
        }
        free(temp[i].old);
    }
    free_fields(&f);
    return status;
}

/* "A | B | C": each in its own child, all at once, joined by pipes. */
static int run_pipeline(struct node *n) {
    pid_t pids[64];
    int count = n->stage_count < 64 ? n->stage_count : 64;
    int input = -1;
    int started = 0;
    struct job *job = job_control ? job_new(n->text) : NULL;
    for (int i = 0; i < count; i++) {
        int fds[2] = { -1, -1 };
        if (i + 1 < count && pipe(fds) < 0) {
            perror("sh: pipe");
            break;
        }
        pid_t pid = fork_job(job, true);
        if (pid == 0) {
            if (input >= 0) {
                dup2(input, 0);
                close(input);
            }
            if (fds[1] >= 0) {
                dup2(fds[1], 1);
                close(fds[1]);
                close(fds[0]);
            }
            exit(run(n->stages[i]));
        }
        if (input >= 0) close(input);
        if (fds[1] >= 0) close(fds[1]);
        input = fds[0];
        if (pid < 0) {
            if (input >= 0) close(input);
            break;
        }
        pids[started++] = pid;
    }
    if (input >= 0) close(input);
    if (job) {
        if (started > 0) return wait_for_job(job);
        job_forget(job);
        return 127;
    }
    int status = 127;
    for (int i = 0; i < started; i++) {
        int s = wait_for(pids[i]);
        if (i == started - 1) status = s;
    }
    return status;
}

static bool should_stop(void) {
    return breaking || continuing || returning || interrupted;
}

static int run_loop(struct node *n) {
    int status = 0;
    loop_depth++;
    for (;;) {
        condition_depth++;
        int test = run(n->a);
        condition_depth--;
        if (returning || breaking || interrupted) break;
        if ((test == 0) != (n->type == N_WHILE)) break;
        status = run(n->b);
        if (continuing) {
            if (--continuing > 0) break;        /* continue 2: the outer loop's */
            continue;
        }
        if (breaking || returning || interrupted) break;
    }
    loop_depth--;
    if (breaking) breaking--;
    return status;
}

static int run_for(struct node *n) {
    struct fields f = { 0 };
    if (n->has_in) {
        if (!expand_words(n->words, n->word_count, &f)) {
            free_fields(&f);
            return 1;
        }
    } else {
        for (int i = 0; i < positional_count; i++) add_field(&f, xstrdup(positional[i]));
    }
    int status = 0;
    loop_depth++;
    for (int i = 0; i < f.count; i++) {
        set_var(n->name, f.list[i], false);
        status = run(n->b);
        if (continuing) {
            if (--continuing > 0) break;
            continue;
        }
        if (breaking || returning || interrupted) break;
    }
    loop_depth--;
    if (breaking) breaking--;
    free_fields(&f);
    return status;
}

static int run_case(struct node *n) {
    char *word = expand_string(n->name, NULL);
    int status = 0;
    for (struct case_item *item = n->cases; item; item = item->next) {
        bool matched = false;
        for (int i = 0; i < item->pattern_count && !matched; i++) {
            char *pattern = expand_pattern(item->patterns[i]);
            matched = fnmatch(pattern, word, 0) == 0;
            free(pattern);
        }
        if (matched) {
            status = item->body ? run(item->body) : 0;
            break;
        }
    }
    free(word);
    return status;
}

static int run_node(struct node *n) {
    int status = 0;
    switch (n->type) {
    case N_SIMPLE:
        status = run_simple(n);
        break;
    case N_PIPELINE:
        status = run_pipeline(n);
        break;
    case N_AND: case N_OR:
        condition_depth++;
        status = run(n->a);
        condition_depth--;
        if (should_stop()) return status;
        last_status = status;
        if ((status == 0) == (n->type == N_AND)) status = run(n->b);
        break;
    case N_LIST:
        run(n->a);
        if (should_stop()) return last_status;
        status = run(n->b);
        break;
    case N_BACKGROUND: {
        bool groups = job_control;
        struct job *job = job_new(n->a->text);
        pid_t pid = fork_job(job, false);
        if (pid == 0) {
            /* Not reading the terminal: its input is /dev/null. With job
               control, SIGTTIN stops it if it tries. */
            int null = groups ? -1 : open("/dev/null", O_RDONLY);
            if (null >= 0) {
                dup2(null, 0);
                close(null);
            }
            exit(run(n->a));
        }
        if (pid > 0) {
            last_background = pid;
            if (interactive && job) fprintf(stderr, "[%d] %d\n", (int)(job - jobs) + 1, pid);
        } else if (job) {
            job_forget(job);
        }
        status = pid < 0 ? 1 : 0;
        break;
    }
    case N_NOT:
        condition_depth++;
        status = !run(n->a);
        condition_depth--;
        break;
    case N_IF:
        condition_depth++;
        status = run(n->a);
        condition_depth--;
        if (should_stop()) return status;
        if (status == 0) status = run(n->b);
        else status = n->c ? run(n->c) : 0;
        break;
    case N_WHILE: case N_UNTIL:
        status = run_loop(n);
        break;
    case N_FOR:
        status = run_for(n);
        break;
    case N_CASE:
        status = run_case(n);
        break;
    case N_GROUP: case N_SUBSHELL: {
        if (n->type == N_SUBSHELL) {
            struct job *job = job_control ? job_new(n->text) : NULL;
            pid_t pid = fork_job(job, true);
            if (pid == 0) {
                if (!apply_redirects(n->redirects, NULL)) _exit(1);
                exit(run(n->a));
            }
            if (pid < 0 && job) job_forget(job);
            status = pid < 0 ? 1 : job ? wait_for_job(job) : wait_for(pid);
            break;
        }
        status = run(n->a);
        break;
    }
    case N_FUNCTION: {
        struct function *f = find_function(n->name);
        if (f == NULL) {
            f = xmalloc(sizeof(*f));
            f->name = xstrdup(n->name);
            f->next = functions;
            functions = f;
        }
        f->body = n->a;
        status = 0;
        break;
    }
    }
    last_status = status;
    if (option_errexit && status != 0 && condition_depth == 0 && !should_stop() &&
        (n->type == N_SIMPLE || n->type == N_PIPELINE || n->type == N_SUBSHELL)) {
        exit(status);
    }
    return status;
}

/* Run a tree. A compound command's redirections ("while read x; do ...
   done < file") hold while it runs; a subshell and a simple command see
   to their own. */
static int run(struct node *n) {
    if (n == NULL) return 0;
    if (n->redirects == NULL || n->type == N_SIMPLE || n->type == N_SUBSHELL) return run_node(n);
    struct saved saved = { .count = 0 };
    int status = 1;
    if (apply_redirects(n->redirects, &saved)) status = run_node(n);
    fflush(stdout);
    fflush(stderr);
    restore_fds(&saved);
    last_status = status;
    return status;
}

/* ---- Builtins ---- */

static int builtin_true(int argc, char **argv) { (void)argc, (void)argv; return 0; }
static int builtin_false(int argc, char **argv) { (void)argc, (void)argv; return 1; }

static int builtin_cd(int argc, char **argv) {
    const char *to = argc > 1 ? argv[1] : get_var("HOME");
    if (to == NULL) to = "/";
    if (strcmp(to, "-") == 0) {
        to = get_var("OLDPWD");
        if (to == NULL) {
            fprintf(stderr, "cd: OLDPWD is not set\n");
            return 1;
        }
        printf("%s\n", to);
    }
    if (chdir(to) < 0) {
        fprintf(stderr, "cd: %s: %s\n", to, strerror(errno));
        return 1;
    }
    char cwd[1024];
    const char *old = get_var("PWD");
    if (old) set_var("OLDPWD", old, false);
    if (getcwd(cwd, sizeof(cwd))) set_var("PWD", cwd, false);
    return 0;
}

static int builtin_pwd(int argc, char **argv) {
    (void)argc, (void)argv;
    char cwd[1024];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        perror("pwd");
        return 1;
    }
    puts(cwd);
    return 0;
}

/* The first exit with stopped jobs only says so; the second one ends them. */
static bool warned_of_jobs;

static bool jobs_hold_exit(void) {
    struct job *j = job_control ? newest_job(NULL) : NULL;      /* a stopped one, if there is any */
    if (warned_of_jobs || j == NULL || !job_stopped(j)) return false;
    fprintf(stderr, "sh: there are stopped jobs (exit again to end them)\n");
    warned_of_jobs = true;
    return true;
}

static int builtin_exit(int argc, char **argv) {
    int status = argc > 1 ? atoi(argv[1]) & 255 : last_status;
    if (jobs_hold_exit()) return 1;
    exit(status);
}

static int builtin_export(int argc, char **argv) {
    if (argc == 1) {
        for (int i = 0; i < var_count; i++) {
            if (vars[i].exported) printf("export %s=\"%s\"\n", vars[i].name, vars[i].value ? vars[i].value : "");
        }
        return 0;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        size_t n = eq ? (size_t)(eq - argv[i]) : strlen(argv[i]);
        if (!valid_name(argv[i], n)) {
            fprintf(stderr, "export: %s: not a name\n", argv[i]);
            status = 1;
            continue;
        }
        if (eq) *eq = '\0';
        set_var(argv[i], eq ? eq + 1 : NULL, true);
        if (eq) *eq = '=';
    }
    return status;
}

static int builtin_unset(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0) continue;
        if (strcmp(argv[i], "-f") == 0) {
            for (int k = i + 1; k < argc; k++) {
                for (struct function **f = &functions; *f; f = &(*f)->next) {
                    if (strcmp((*f)->name, argv[k]) == 0) {
                        *f = (*f)->next;                /* its tree stays in its arena */
                        break;
                    }
                }
            }
            return 0;
        }
        unset_var(argv[i]);
    }
    return 0;
}

/* Positional parameters are copied, so they outlive what they came from. */
static void set_positional(int count, char **values) {
    char **copy = xmalloc(sizeof(char *) * (size_t)(count + 1));
    for (int i = 0; i < count; i++) copy[i] = xstrdup(values[i]);
    copy[count] = NULL;
    positional = copy;                          /* the old ones may be a caller's: not freed */
    positional_count = count;
}

static int builtin_set(int argc, char **argv) {
    if (argc == 1) {
        for (int i = 0; i < var_count; i++) printf("%s=%s\n", vars[i].name, vars[i].value ? vars[i].value : "");
        return 0;
    }
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if ((a[0] != '-' && a[0] != '+') || a[1] == '\0') break;
        bool on = a[0] == '-';
        for (const char *p = a + 1; *p; p++) {
            if (*p == 'e') option_errexit = on;
            else if (*p == 'x') option_trace = on;
            else {
                fprintf(stderr, "set: unknown option %c\n", *p);
                return 2;
            }
        }
    }
    if (i < argc || (i > 1 && strcmp(argv[i - 1], "--") == 0)) set_positional(argc - i, argv + i);
    return 0;
}

static int builtin_shift(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 1;
    if (n < 0 || n > positional_count) {
        fprintf(stderr, "shift: can't shift that many\n");
        return 1;
    }
    positional += n;
    positional_count -= n;
    return 0;
}

static int builtin_echo(int argc, char **argv) {
    int i = 1;
    bool newline = true;
    if (argc > 1 && strcmp(argv[1], "-n") == 0) newline = false, i++;
    struct text t = { 0 };
    for (int first = i; i < argc; i++) {
        if (i > first) text_char(&t, ' ');
        text_string(&t, argv[i]);
    }
    if (newline) text_char(&t, '\n');
    if (t.length) fwrite(t.s, 1, t.length, stdout);
    free(t.s);
    return ferror(stdout) ? 1 : 0;
}

/* test / [ */
static int test_unary(const char *op, const char *arg) {
    struct stat st;
    switch (op[1]) {
    case 'z': return arg[0] == '\0';
    case 'n': return arg[0] != '\0';
    case 'e': return stat(arg, &st) == 0;
    case 'f': return stat(arg, &st) == 0 && S_ISREG(st.st_mode);
    case 'd': return stat(arg, &st) == 0 && S_ISDIR(st.st_mode);
    case 'L': case 'h': return lstat(arg, &st) == 0 && S_ISLNK(st.st_mode);
    case 'p': return stat(arg, &st) == 0 && S_ISFIFO(st.st_mode);
    case 'c': return stat(arg, &st) == 0 && S_ISCHR(st.st_mode);
    case 's': return stat(arg, &st) == 0 && st.st_size > 0;
    case 'r': return access(arg, R_OK) == 0;
    case 'w': return access(arg, W_OK) == 0;
    case 'x': return access(arg, X_OK) == 0;
    case 't': return isatty(atoi(arg));
    }
    return -1;
}

static bool is_number(const char *s) {
    if (*s == '-' || *s == '+') s++;
    if (!isdigit((unsigned char)*s)) return false;
    while (isdigit((unsigned char)*s)) s++;
    return *s == '\0';
}

static int test_binary(const char *a, const char *op, const char *b) {
    if (strcmp(op, "=") == 0 || strcmp(op, "==") == 0) return strcmp(a, b) == 0;
    if (strcmp(op, "!=") == 0) return strcmp(a, b) != 0;
    if (strcmp(op, "<") == 0) return strcmp(a, b) < 0;
    if (strcmp(op, ">") == 0) return strcmp(a, b) > 0;
    static const char *ops[] = { "-eq", "-ne", "-lt", "-le", "-gt", "-ge" };
    for (int i = 0; i < 6; i++) {
        if (strcmp(op, ops[i]) != 0) continue;
        if (!is_number(a) || !is_number(b)) {
            fprintf(stderr, "test: %s: a number is needed\n", is_number(a) ? b : a);
            return -1;
        }
        long x = atol(a), y = atol(b);
        switch (i) {
        case 0: return x == y;
        case 1: return x != y;
        case 2: return x < y;
        case 3: return x <= y;
        case 4: return x > y;
        default: return x >= y;
        }
    }
    return -2;
}

/* One test of 1-3 words, with ! in front; -1 on an error. */
static int test_primary(char **w, int n, int *used) {
    if (n >= 1 && strcmp(w[0], "!") == 0) {
        int r = test_primary(w + 1, n - 1, used);
        if (r < 0) return r;                    /* then *used was not set */
        (*used)++;
        return !r;
    }
    if (n >= 3) {
        int r = test_binary(w[0], w[1], w[2]);
        if (r != -2) {
            *used = 3;
            return r;
        }
    }
    if (n >= 2 && w[0][0] == '-' && w[0][1] && !w[0][2]) {
        int r = test_unary(w[0], w[1]);
        if (r >= 0) {
            *used = 2;
            return r;
        }
    }
    if (n >= 1) {
        *used = 1;
        return w[0][0] != '\0';
    }
    return -1;
}

static int builtin_test(int argc, char **argv) {
    int n = argc - 1;
    char **w = argv + 1;
    if (strcmp(argv[0], "[") == 0) {
        if (n == 0 || strcmp(w[n - 1], "]") != 0) {
            fprintf(stderr, "[: missing \"]\"\n");
            return 2;
        }
        n--;
    }
    if (n == 0) return 1;
    /* -a binds tighter than -o, both left to right. */
    int result = 0;
    bool any_or = false;
    int and_result = 1;
    int i = 0;
    while (i < n) {
        int used;
        int r = test_primary(w + i, n - i, &used);
        if (r < 0) {
            fprintf(stderr, "test: bad expression\n");
            return 2;
        }
        and_result = and_result && r;
        i += used;
        if (i < n && strcmp(w[i], "-a") == 0) {
            i++;
            continue;
        }
        if (i < n && strcmp(w[i], "-o") == 0) {
            result = result || and_result;
            any_or = true;
            and_result = 1;
            i++;
            continue;
        }
        if (i < n) {
            fprintf(stderr, "test: %s: unexpected\n", w[i]);
            return 2;
        }
    }
    result = any_or ? (result || and_result) : and_result;
    return result ? 0 : 1;
}

/* read [-r] [-p PROMPT] [NAME...]: one line, split at IFS; the last name
   gets the rest. A byte at a time, so the rest stays for the next reader. */
static int builtin_read(int argc, char **argv) {
    bool raw = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (strcmp(argv[i], "-r") == 0) raw = true;
        else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) fputs(argv[++i], stderr);
        else break;
    }
    struct text line = { 0 };
    bool got_newline = false;
    char c;
    while (read(0, &c, 1) == 1) {
        if (c == '\\' && !raw) {
            char next;
            if (read(0, &next, 1) != 1) break;
            if (next != '\n') text_char(&line, next);
            continue;
        }
        if (c == '\n') {
            got_newline = true;
            break;
        }
        text_char(&line, c);
    }
    const char *ifs = get_var("IFS");
    if (ifs == NULL) ifs = " \t\n";
    if (line.s == NULL) text_add(&line, "", 0);  /* writable, even if empty */
    char *p = line.s;
    int names = argc - i;
    if (names == 0) {
        set_var("REPLY", p, false);
    }
    for (int k = 0; k < names; k++) {
        while (*p && strchr(ifs, *p)) p++;
        char *start = p;
        if (k == names - 1) {
            size_t n = strlen(p);                   /* the rest, less trailing blanks */
            while (n > 0 && strchr(ifs, p[n - 1])) n--;
            p[n] = '\0';
            p += n;
        } else {
            while (*p && !strchr(ifs, *p)) p++;
            if (*p) *p++ = '\0';
        }
        set_var(argv[i + k], start, false);
    }
    bool any = got_newline || line.length > 0;
    free(line.s);
    return any ? 0 : 1;
}

/* The job that `name` stands for: %N, %+ and %% (the newest), %- (the one
   before), %TEXT (how it begins), or N. NULL, with a message, if there is none. */
static struct job *find_job(const char *who, const char *name) {
    const char *what = name[0] == '%' ? name + 1 : name;
    struct job *j = NULL;
    if (*what == '\0' || strcmp(what, "+") == 0 || strcmp(what, "%") == 0) {
        j = newest_job(NULL);
    } else if (strcmp(what, "-") == 0) {
        j = newest_job(newest_job(NULL));
    } else if (is_number(what)) {
        int number = atoi(what);
        if (number >= 1 && number <= JOBS_MAX && jobs[number - 1].used) j = &jobs[number - 1];
    } else {
        for (int k = 0; k < JOBS_MAX && j == NULL; k++) {
            if (jobs[k].used && strncmp(jobs[k].command, what, strlen(what)) == 0) j = &jobs[k];
        }
    }
    if (j == NULL) fprintf(stderr, "%s: %s: no such job\n", who, name);
    return j;
}

static int builtin_wait(int argc, char **argv) {
    if (argc > 1) {
        int status = 0;
        for (int i = 1; i < argc && !interrupted; i++) {
            struct job *j = argv[i][0] == '%' ? find_job(argv[0], argv[i]) : NULL;
            if (argv[i][0] == '%' && j == NULL) status = 127;
            else status = wait_for_pid(j ? j->processes[j->count - 1].pid : atoi(argv[i]));
        }
        return status;
    }
    int status;
    pid_t pid;
    while (!interrupted && ((pid = waitpid(-1, &status, 0)) > 0 || errno == EINTR)) if (pid > 0) note_child(pid, status);
    return interrupted ? 130 : 0;
}

/* jobs [-l | -p]: the jobs; with their first process's id; or only that. */
static int builtin_jobs(int argc, char **argv) {
    bool with_pids = argc > 1 && strcmp(argv[1], "-l") == 0, only_pids = argc > 1 && strcmp(argv[1], "-p") == 0;
    check_jobs();
    for (int k = 0; k < JOBS_MAX; k++) {
        struct job *j = &jobs[k];
        if (!j->used) continue;
        if (only_pids) printf("%d\n", j->processes[0].pid);
        else print_job(j, with_pids, stdout);
        j->changed = false;
        if (job_done(j)) job_forget(j);
    }
    return 0;
}

/* fg [%N]: a job to the foreground, going on if it was stopped. */
static int builtin_fg(int argc, char **argv) {
    if (!job_control) {
        fprintf(stderr, "fg: there is no job control here (open a terminal window)\n");
        return 1;
    }
    check_jobs();
    struct job *j = find_job("fg", argc > 1 ? argv[1] : "%+");
    if (j == NULL) return 1;
    fprintf(stderr, "%s\n", j->command);
    if (job_done(j)) return wait_for_job(j);
    if (j->has_modes) tcsetattr(terminal_fd, TCSADRAIN, &j->modes);
    tcsetpgrp(terminal_fd, j->group);
    continue_job(j);
    return wait_for_job(j);
}

/* bg [%N...]: stopped jobs go on in the background. */
static int builtin_bg(int argc, char **argv) {
    if (!job_control) {
        fprintf(stderr, "bg: there is no job control here (open a terminal window)\n");
        return 1;
    }
    check_jobs();
    int status = 0;
    for (int i = 1; i < argc || i == 1; i++) {
        struct job *j = find_job("bg", i < argc ? argv[i] : "%+");
        if (j == NULL || job_done(j)) {
            status = 1;
            continue;
        }
        continue_job(j);
        fprintf(stderr, "[%d]  %s &\n", (int)(j - jobs) + 1, j->command);
    }
    return status;
}

/* kill, as the program, but it also knows jobs: %N is the job's group. */
static int builtin_kill(int argc, char **argv) {
    char **args = xmalloc(sizeof(char *) * (size_t)(argc + 2));
    char *numbers = xmalloc((size_t)argc * 16);
    struct job *woken[JOBS_MAX];
    int count = 0, woken_count = 0, i = 1;
    bool stops = false;
    args[count++] = "/bin/kill";
    if (i < argc && argv[i][0] == '-') {
        stops = strstr(argv[i], "STOP") || strstr(argv[i], "TSTP") || strcmp(argv[i], "-l") == 0;
        args[count++] = argv[i++];
    } else {
        args[count++] = "-TERM";                /* or a group's "-123" would be the signal */
    }
    bool ok = true;
    for (; i < argc; i++) {
        args[count] = argv[i];
        if (argv[i][0] == '%') {
            struct job *j = find_job("kill", argv[i]);
            if (j == NULL) {
                ok = false;
                continue;
            }
            args[count] = numbers + i * 16;
            snprintf(args[count], 16, "%d", j->group ? -j->group : j->processes[0].pid);
            if (job_stopped(j) && !stops && woken_count < JOBS_MAX) woken[woken_count++] = j;
        }
        count++;
    }
    args[count] = NULL;
    int status = 1;
    if (count > 2 || argc < 3) {
        pid_t pid = fork_child();
        if (pid == 0) exec_program(args);
        status = pid < 0 ? 1 : wait_for(pid);
    }
    /* A stopped job takes the signal only when it goes on. */
    for (int k = 0; k < woken_count; k++) continue_job(woken[k]);
    free(args);
    free(numbers);
    return ok ? status : 1;
}

static int builtin_eval(int argc, char **argv) {
    struct text t = { 0 };
    for (int i = 1; i < argc; i++) {
        if (i > 1) text_char(&t, ' ');
        text_string(&t, argv[i]);
    }
    int status = t.s ? run_string(t.s, "eval") : 0;
    free(t.s);
    return status;
}

static int builtin_source(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "%s: a file is needed\n", argv[0]);
        return 2;
    }
    char path[1024];
    if (!find_program(argv[1], path, sizeof(path)) && access(argv[1], F_OK) == 0) {
        snprintf(path, sizeof(path), "%s", argv[1]);
    }
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        fprintf(stderr, "%s: %s: %s\n", argv[0], argv[1], strerror(errno));
        return 1;
    }
    struct text t = { 0 };
    char buffer[4096];
    size_t n;
    while ((n = fread(buffer, 1, sizeof(buffer), f)) > 0) text_add(&t, buffer, n);
    fclose(f);
    source_depth++;
    int status = run_string(t.s ? t.s : "", argv[1]);
    source_depth--;
    if (returning) {
        returning = false;
        status = last_status;
    }
    free(t.s);
    return status;
}

static int builtin_exec(int argc, char **argv) {
    if (argc < 2) return 0;
    fflush(NULL);
    child_signals();
    exec_program(argv + 1);
    return 127;
}

static int builtin_return(int argc, char **argv) {
    if (function_depth == 0 && source_depth == 0) {
        fprintf(stderr, "return: not in a function\n");
        return 1;
    }
    last_status = argc > 1 ? atoi(argv[1]) & 255 : last_status;
    returning = true;
    return last_status;
}

static int builtin_break(int argc, char **argv) {
    if (loop_depth == 0) return 0;
    int n = argc > 1 ? atoi(argv[1]) : 1;
    if (n < 1) n = 1;
    if (n > loop_depth) n = loop_depth;
    if (strcmp(argv[0], "break") == 0) breaking = n;
    else continuing = n;
    return 0;
}

static int builtin_type(int argc, char **argv) {
    int status = 0;
    for (int i = 1; i < argc; i++) {
        char path[1024];
        if (find_function(argv[i])) printf("%s is a function\n", argv[i]);
        else if (find_builtin(argv[i])) printf("%s is a shell builtin\n", argv[i]);
        else if (find_program(argv[i], path, sizeof(path))) printf("%s is %s\n", argv[i], path);
        else {
            printf("%s: not found\n", argv[i]);
            status = 1;
        }
    }
    return status;
}

static int builtin_umask(int argc, char **argv) {
    if (argc == 1) {
        mode_t old = umask(0);
        umask(old);
        printf("%04o\n", (unsigned)old);
        return 0;
    }
    umask((mode_t)strtol(argv[1], NULL, 8));
    return 0;
}

static const struct {
    const char *name;
    builtin_fn fn;
} builtins[] = {
    { ":", builtin_true }, { "true", builtin_true }, { "false", builtin_false },
    { "cd", builtin_cd }, { "pwd", builtin_pwd }, { "exit", builtin_exit },
    { "export", builtin_export }, { "unset", builtin_unset }, { "set", builtin_set },
    { "shift", builtin_shift }, { "echo", builtin_echo }, { "test", builtin_test },
    { "[", builtin_test }, { "read", builtin_read }, { "wait", builtin_wait },
    { "eval", builtin_eval }, { ".", builtin_source }, { "source", builtin_source },
    { "exec", builtin_exec }, { "return", builtin_return }, { "break", builtin_break },
    { "continue", builtin_break }, { "type", builtin_type }, { "umask", builtin_umask },
    { "jobs", builtin_jobs }, { "fg", builtin_fg }, { "bg", builtin_bg }, { "kill", builtin_kill },
};

static builtin_fn find_builtin(const char *name) {
    for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++) {
        if (strcmp(builtins[i].name, name) == 0) return builtins[i].fn;
    }
    return NULL;
}

/* ---- Reading and running input ---- */

/* One line from standard input, a byte at a time (so a command that
   reads the rest of the input gets it). False at the end. */
static bool read_input_line(void) {
    bool any = false;
    char c;
    for (;;) {
        ssize_t n = read(0, &c, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        any = true;
        text_char(&in.buffer, c);
        if (c == '\n') return true;
    }
    if (any) text_char(&in.buffer, '\n');       /* a last line without its newline */
    return any;
}

/* Tab: a command's name (a builtin, or a program in $PATH), or a file. */
static void complete_word(const char *word, int word_number, line_add_fn add) {
    const char *slash = strrchr(word, '/'), *path = get_var("PATH");
    char dir[512], name[1024];
    if (word_number == 0 && slash == NULL) {
        for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++) add(builtins[i].name);
        for (const char *p = path ? path : "/bin"; *p; ) {
            size_t n = strcspn(p, ":");
            snprintf(dir, sizeof(dir), "%.*s", (int)n, p);
            DIR *d = opendir(dir);
            struct dirent *e;
            while (d && (e = readdir(d)) != NULL) if (e->d_name[0] != '.') add(e->d_name);
            if (d) closedir(d);
            p += n + (p[n] == ':');
        }
        return;
    }
    int before = slash ? (int)(slash + 1 - word) : 0;       /* "src/" in "src/ma" */
    snprintf(dir, sizeof(dir), "%.*s", before, word);
    DIR *d = opendir(before ? dir : ".");
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        struct stat st;
        if (e->d_name[0] == '.' && word[before] != '.') continue;
        if (snprintf(name, sizeof(name) - 1, "%s%s", dir, e->d_name) >= (int)sizeof(name) - 1) continue;
        if (stat(name, &st) == 0 && S_ISDIR(st.st_mode)) strcat(name, "/");
        add(name);
    }
    if (d) closedir(d);
}

static bool can_edit;               /* the terminal gives us single keys: line_edit works */

/* The next line of commands, with a prompt if someone types them. False at
   the end. After Ctrl+C the line is empty and *cancelled is set. */
static bool read_command_line(const char *name, const char *fallback, bool *cancelled) {
    *cancelled = false;
    if (!interactive) return read_input_line();
    report_jobs();
    const char *format = get_var(name);
    char *shown = expand_string(format ? format : fallback, NULL);
    bool ok;
    if (can_edit) {
        static char line[4096];
        fflush(NULL);
        enum line_result result = line_edit(shown, line, sizeof(line), complete_word);
        ok = result != LINE_END;
        *cancelled = result == LINE_CANCELLED;
        if (result == LINE_OK) {
            line_history_add(line);
            text_string(&in.buffer, line);
        }
        if (ok) text_char(&in.buffer, '\n');
    } else {
        fputs(shown, stderr);
        ok = read_input_line();
    }
    free(shown);
    return ok;
}

/* Parse and run commands from `in` until its end. In stdin mode, lines
   are read as they are needed. */
static int run_input(void) {
    int status = 0;
    for (;;) {
        if (!in.from_file && in.pos >= in.buffer.length) {
            in.buffer.length = in.pos = 0;      /* all used: start the buffer again */
            if (in.buffer.s) in.buffer.s[0] = '\0';
            bool cancelled;
            if (!read_command_line("PS1", "$ ", &cancelled)) {
                if (interactive && jobs_hold_exit()) continue;
                break;
            }
        }
        size_t start = in.pos;
        int line = in.line;
        struct arena *a = calloc(1, sizeof(*a));
        if (a == NULL) out_of_memory();
        arena = a;
        struct node *n;
        for (;;) {
            have_token = false;
            heredoc_count = 0;
            in.incomplete = in.error = false;
            n = parse_complete_command();
            if (!in.incomplete) break;
            if (in.from_file) {
                in.incomplete = false;
                syntax_error("unexpected end of the input");
                break;
            }
            /* Not finished: read another line and parse it all again. */
            in.pos = start;
            in.line = line;
            bool cancelled;
            bool more = read_command_line("PS2", "> ", &cancelled);
            if (cancelled) {                    /* Ctrl+C: forget all of it */
                in.pos = in.buffer.length;
                in.incomplete = false;
                n = NULL;
                break;
            }
            if (!more) {
                in.incomplete = false;
                syntax_error("unexpected end of the input");
                break;
            }
            arena_free(arena);
            arena = a = calloc(1, sizeof(*a));
            if (a == NULL) out_of_memory();
        }
        if (in.error) {
            status = last_status = 2;
            arena_free(a);
            if (!interactive) return status;
            /* Drop the rest of the line. */
            in.pos = in.buffer.length;
            continue;
        }
        if (n == NULL) {
            arena_free(a);
            if (in.pos >= in.buffer.length && in.from_file) break;
            continue;
        }
        bool exits = n->type == N_SIMPLE && n->word_count > 0 && strcmp(n->words[0], "exit") == 0;
        status = run(n);
        if (!exits) warned_of_jobs = false;
        if (interrupted && !in.from_file) {     /* the rest of the line goes too */
            in.pos = in.buffer.length;
            interrupted = 0;
            if (last_status == 0) status = last_status = 130;
        }
        arena_free(a);
        if (interrupted) break;                 /* eval or source: give up all of it */
        if (returning || breaking || continuing) break;
    }
    return status;
}

static int run_string(const char *text, const char *name) {
    /* Keep the reader's state: this may be eval or "." inside a script. */
    typeof(in) saved_in = in;
    struct token saved_token = token;
    bool saved_have = have_token;
    struct arena *saved_arena = arena;
    memset(&in, 0, sizeof(in));
    text_string(&in.buffer, text);
    in.from_file = true;
    in.line = 1;
    in.name = name;
    int status = in.buffer.s ? run_input() : 0;
    free(in.buffer.s);
    in = saved_in;
    token = saved_token;
    have_token = saved_have;
    arena = saved_arena;
    return status;
}

/* Ctrl+C while a builtin runs, or on the text console: loops end. */
static void on_interrupt(int sig) {
    (void)sig;
    interrupted = 1;
}

int main(int argc, char **argv) {
    /* The environment becomes exported variables. */
    for (char **e = environ; e && *e; e++) {
        char *eq = strchr(*e, '=');
        if (eq == NULL) continue;
        *eq = '\0';
        set_var(*e, eq + 1, true);
        *eq = '=';
    }
    if (get_var("PATH") == NULL) set_var("PATH", "/bin", true);
    if (get_var("HOME") == NULL) set_var("HOME", "/", true);
    char cwd[1024];
    if (getcwd(cwd, sizeof(cwd))) set_var("PWD", cwd, true);
    set_var("IFS", " \t\n", false);

    int i = 1;
    const char *command = NULL;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            command = argv[++i];
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 'e') option_errexit = true;
            else if (*p == 'x') option_trace = true;
            else if (*p == 'i') interactive = true;
            else if (*p != 's') {
                fprintf(stderr, "sh: unknown option -%c\n", *p);
                fprintf(stderr, "Usage: sh [-ex] [FILE [ARGS] | -c COMMAND [NAME [ARGS]]]\n");
                return 2;
            }
        }
    }

    if (command) {
        if (i < argc) script_name = argv[i++];
        set_positional(argc - i, argv + i);
        int status = run_string(command, script_name);
        exit(status);
    }
    if (i < argc) {
        /* sh FILE [ARGS] */
        script_name = argv[i];
        FILE *f = fopen(argv[i], "r");
        if (f == NULL) {
            fprintf(stderr, "sh: %s: %s\n", argv[i], strerror(errno));
            return 127;
        }
        struct text t = { 0 };
        char buffer[4096];
        size_t n;
        while ((n = fread(buffer, 1, sizeof(buffer), f)) > 0) text_add(&t, buffer, n);
        fclose(f);
        set_positional(argc - i - 1, argv + i + 1);
        /* Skip a "#!" line: the lexer would take it as a comment anyway. */
        int status = run_string(t.s ? t.s : "", argv[i]);
        free(t.s);
        exit(status);
    }
    /* Commands from standard input. */
    set_positional(0, argv);
    if (isatty(0)) interactive = true;
    if (interactive) {
        struct sigaction act = { .sa_handler = on_interrupt };  /* no SA_RESTART: it ends `wait` */
        sigaction(SIGINT, &act, NULL);          /* Ctrl+C is for the command running */
        signal(SIGQUIT, SIG_IGN);
        start_job_control();
        can_edit = line_can_edit();
    }
    in.line = 1;
    in.name = "sh";
    int status = run_input();
    if (interactive) fputc('\n', stderr);
    exit(status);
}
