/* Commands that read text files line by line. */
#include <stdint.h>
#include "shell.h"
#include "print.h"
#include "string.h"
#include "vfs.h"
#include "heap.h"
#include "path.h"
#include "console.h"
#include "keyboard.h"

/* Read the file a user named into memory, with a '\0' after it.
   Prints an error and returns NULL if it cannot. The caller kfrees it. */
static char *load_text(const char *command, const char *name) {
    char path[PATH_MAX];
    struct vfs_node file;
    if (!shell_path(name, path)) return NULL;
    if (!vfs_find(path, &file) || file.is_directory) {
        shell_error("%s: no such file: %s\n", command, name);
        return NULL;
    }
    char *text = (char *)vfs_read_file(&file);
    if (text == NULL) shell_error("%s: could not read %s\n", command, name);
    return text;
}

/* Text from a file, or, when `name` is NULL, the command's input: what
   came down a pipe, or lines typed until Ctrl+D. NULL if there is none. */
static char *load_input(const char *command, const char *name) {
    return name ? load_text(command, name) : shell_read_input();
}

/* Print one line of `text` (up to, not including, its '\n'). */
static void print_line(const char *line, size_t length) {
    for (size_t i = 0; i < length; i++) kprintf("%c", line[i]);
    kprintf("\n");
}

/* The length of the line starting at `p`, without its '\n'. */
static size_t line_length(const char *p) {
    size_t n = 0;
    while (p[n] && p[n] != '\n') n++;
    return n;
}

/* Read "-n N" or "-N" at argv[*i], moving *i past it. */
static bool parse_count(int argc, char **argv, int *i, int *count) {
    const char *digits = NULL;
    if (strcmp(argv[*i], "-n") == 0 && *i + 1 < argc) digits = argv[++*i];
    else if (argv[*i][0] == '-' && argv[*i][1] >= '0' && argv[*i][1] <= '9') digits = argv[*i] + 1;
    if (digits == NULL) return false;
    int n = 0;
    for (; *digits >= '0' && *digits <= '9'; digits++) n = n * 10 + (*digits - '0');
    if (*digits != '\0') return false;
    *count = n;
    (*i)++;
    return true;
}

/* ---- cat ----------------------------------------------------------------- */

static void cmd_cat(int argc, char **argv) {
    bool numbers = argc > 1 && strcmp(argv[1], "-n") == 0;
    int first = numbers ? 2 : 1;
    int line_number = 1;                         /* cat -n counts across all the files */
    /* No files: read the input instead (i == argc names "no file"). */
    for (int i = first; i < argc || i == first; i++) {   /* cat A B prints A, then B */
        char *text = load_input(argv[0], i < argc ? argv[i] : NULL);
        if (text == NULL) continue;
        for (const char *p = text; *p; ) {
            size_t n = line_length(p);
            if (numbers) kprintf("%6d  ", line_number++);
            print_line(p, n);
            p += n;
            if (*p == '\n') p++;
        }
        kfree(text);
    }
}

/* ---- head and tail ------------------------------------------------------- */

static void head_or_tail(int argc, char **argv, bool tail) {
    int count = 10, i = 1;
    if (i < argc && argv[i][0] == '-' && !parse_count(argc, argv, &i, &count)) {
        shell_usage(argv[0]);
        return;
    }
    bool several = argc - i > 1;
    for (int first = i; i < argc || i == first; i++) {   /* no files: the input */
        char *text = load_input(argv[0], i < argc ? argv[i] : NULL);
        if (text == NULL) continue;
        if (several) kprintf("==> %s <==\n", argv[i]);   /* which file this is */
        const char *start = text;
        if (tail) {
            /* Walk back from the end, counting line breaks. A '\n' at the
               very end finishes the last line; it does not start a new one. */
            size_t length = strlen(text);
            size_t end = length > 0 && text[length - 1] == '\n' ? length - 1 : length;
            int seen = 0;
            size_t p = end;
            while (p > 0) {
                if (text[p - 1] == '\n' && ++seen == count) break;
                p--;
            }
            start = text + p;
        }
        int printed = 0;
        for (const char *p = start; *p && printed < count; printed++) {
            size_t n = line_length(p);
            print_line(p, n);
            p += n;
            if (*p == '\n') p++;
        }
        kfree(text);
    }
}

static void cmd_head(int argc, char **argv) {
    head_or_tail(argc, argv, false);
}

static void cmd_tail(int argc, char **argv) {
    head_or_tail(argc, argv, true);
}

/* ---- grep ----------------------------------------------------------------- */

static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

/* Is `word` somewhere in the `length` characters of `line`? */
static bool line_contains(const char *line, size_t length, const char *word, bool any_case) {
    size_t n = strlen(word);
    for (size_t start = 0; start + n <= length; start++) {
        size_t i = 0;
        while (i < n && (any_case ? lower(line[start + i]) == lower(word[i])
                                  : line[start + i] == word[i])) i++;
        if (i == n) return true;
    }
    return false;
}

static void cmd_grep(int argc, char **argv) {
    bool any_case = false, numbers = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        for (const char *f = argv[i] + 1; *f; f++) {
            if (*f == 'i') any_case = true;      /* -i: ignore upper and lower case */
            else if (*f == 'n') numbers = true;  /* -n: show line numbers           */
            else { shell_usage(argv[0]); return; }
        }
    }
    if (i == argc) {
        shell_usage(argv[0]);
        return;
    }
    const char *word = argv[i++];
    bool several = argc - i > 1;
    bool found = false;
    for (int first = i; i < argc || i == first; i++) {   /* no files: the input */
        char *text = load_input(argv[0], i < argc ? argv[i] : NULL);
        if (text == NULL) continue;
        int line_number = 1;
        for (const char *p = text; *p; line_number++) {
            size_t n = line_length(p);
            if (line_contains(p, n, word, any_case)) {
                found = true;
                if (several) kprintf("%s:", argv[i]);
                if (numbers) kprintf("%d:", line_number);
                print_line(p, n);
            }
            p += n;
            if (*p == '\n') p++;
        }
        kfree(text);
    }
    /* Finding nothing counts as failing, so "grep x f && echo yes" works. */
    if (!found) shell_failed();
}

/* ---- wc ------------------------------------------------------------------- */

/* Count the lines, words and bytes of `text`. */
static void count_text(const char *text, size_t *lines, size_t *words, size_t *bytes) {
    bool in_word = false;
    *lines = *words = *bytes = 0;
    for (const char *p = text; *p; p++) {
        (*bytes)++;
        if (*p == '\n') (*lines)++;
        bool space = *p == ' ' || *p == '\n' || *p == '\t';
        if (!space && !in_word) (*words)++;      /* a word starts here */
        in_word = !space;
    }
}

static void cmd_wc(int argc, char **argv) {
    bool only_lines = argc > 1 && strcmp(argv[1], "-l") == 0;
    int first = only_lines ? 2 : 1;
    size_t total_lines = 0, total_words = 0, total_bytes = 0;
    for (int i = first; i < argc || i == first; i++) {   /* no files: the input */
        const char *name = i < argc ? argv[i] : NULL;
        char *text = load_input(argv[0], name);
        if (text == NULL) continue;
        size_t lines, words, bytes;
        count_text(text, &lines, &words, &bytes);
        kfree(text);
        if (only_lines) kprintf("%7lu", lines);
        else kprintf("%7lu %7lu %7lu", lines, words, bytes);
        kprintf(name ? " %s\n" : "\n", name);
        total_lines += lines;
        total_words += words;
        total_bytes += bytes;
    }
    if (argc - first > 1) {                      /* several files: add them up */
        if (only_lines) kprintf("%7lu total\n", total_lines);
        else kprintf("%7lu %7lu %7lu total\n", total_lines, total_words, total_bytes);
    }
}

/* ---- less ------------------------------------------------------------------ */

static void cmd_less(int argc, char **argv) {
    if (argc > 2) {
        shell_usage(argv[0]);
        return;
    }
    char *text = load_input(argv[0], argc == 2 ? argv[1] : NULL);
    if (text == NULL) return;
    size_t columns = console_columns();
    size_t page = console_rows() - 1;            /* keep the last row for the prompt */
    size_t rows_left = page;
    for (const char *p = text; *p; ) {
        if (rows_left == 0) {
            kprintf("-- more: Space next page, Enter next line, q quit --");
            int key;
            do key = keyboard_getchar(); while (key != ' ' && key != '\n' && key != 'q');
            kprintf("\r                                                     \r");
            if (key == 'q') break;
            rows_left = key == ' ' ? page : 1;
        }
        size_t n = line_length(p);
        print_line(p, n);
        size_t rows = n == 0 ? 1 : (n + columns - 1) / columns;   /* long lines wrap */
        rows_left = rows_left > rows ? rows_left - rows : 0;
        p += n;
        if (*p == '\n') p++;
    }
    kfree(text);
}

const struct command text_commands[] = {
    { "cat",  "cat [-n] [FILE...]",  "print files (-n numbers the lines)",       NEEDS_FILES, cmd_cat },
    { "head", "head [-n N] [FILE...]", "print the first N lines (10 if not given)", NEEDS_FILES, cmd_head },
    { "tail", "tail [-n N] [FILE...]", "print the last N lines (10 if not given)", NEEDS_FILES, cmd_tail },
    { "grep", "grep [-in] WORD [FILE...]", "print the lines that contain WORD", NEEDS_FILES, cmd_grep },
    { "wc",   "wc [-l] [FILE...]",   "count lines, words and bytes (-l: lines only)", NEEDS_FILES, cmd_wc },
    { "less", "less [FILE]",         "show a file a screen at a time",           NEEDS_FILES, cmd_less },
    { NULL, NULL, NULL, NEEDS_FILES, NULL },
};
