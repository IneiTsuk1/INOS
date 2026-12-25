/* Commands that read text files line by line. */
#include <stdint.h>
#include "shell.h"
#include "print.h"
#include "string.h"
#include "heap.h"
#include "console.h"
#include "keyboard.h"

/* Print text as it is: in pieces, for interrupts are off while one prints. */
static void print_text(const char *text, size_t length) {
    while (length > 0) {
        size_t n = length < 1024 ? length : 1024;
        print_bytes(text, n, false);
        text += n;
        length -= n;
    }
}

/* Print one line, given without its '\n'. */
static void print_line(const char *line, size_t length) {
    print_text(line, length);
    kprintf("\n");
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
        struct shell_input in;
        const char *text;
        size_t length;
        if (!shell_input_open(&in, argv[0], i < argc ? argv[i] : NULL)) continue;
        if (numbers) {
            while (shell_input_line(&in, &text, &length)) {
                kprintf("%6d  ", line_number++);
                print_line(text, length);
            }
        } else {
            char last = '\n';
            while (shell_input_piece(&in, &text, &length)) {
                print_text(text, length);
                last = text[length - 1];
            }
            if (last != '\n') kprintf("\n");     /* so the next thing starts on its own line */
        }
        shell_input_close(&in);
    }
}

/* ---- head and tail ------------------------------------------------------- */

static void print_head(struct shell_input *in, int count) {
    const char *line;
    size_t length;
    for (int i = 0; i < count && shell_input_line(in, &line, &length); i++) print_line(line, length);
}

/* The last `count` lines are known only at the end, so keep that many (each
   with its '\n') in memory, letting go of the oldest as new ones come. */
static void print_tail(struct shell_input *in, int count) {
    char *kept = NULL;
    size_t start = 0, end = 0, capacity = 0;     /* kept[start] to kept[end - 1] */
    int lines = 0;
    const char *line;
    size_t length;
    while (count > 0 && shell_input_line(in, &line, &length)) {
        if (lines == count) {                    /* the oldest one goes */
            while (kept[start] != '\n') start++;
            start++;
            lines--;
        }
        if (kept == NULL || end + length + 1 > capacity) {
            /* Full: move the lines to the front of a buffer that is twice as
               big as they need, so that this happens only now and then. */
            size_t held = end - start;
            size_t size = (held + length + 1) * 2;
            char *bigger = kmalloc(size);
            if (bigger == NULL) {
                shell_error("tail: out of memory\n");
                break;
            }
            if (held > 0) memcpy(bigger, kept + start, held);
            kfree(kept);
            kept = bigger;
            capacity = size;
            start = 0;
            end = held;
        }
        memcpy(kept + end, line, length);
        end += length;
        kept[end++] = '\n';
        lines++;
    }
    if (!in->cancelled) print_text(kept + start, end - start);
    kfree(kept);
}

static void head_or_tail(int argc, char **argv, bool tail) {
    int count = 10, i = 1;
    if (i < argc && argv[i][0] == '-' && !parse_count(argc, argv, &i, &count)) {
        shell_usage(argv[0]);
        return;
    }
    bool several = argc - i > 1;
    for (int first = i; i < argc || i == first; i++) {   /* no files: the input */
        struct shell_input in;
        if (!shell_input_open(&in, argv[0], i < argc ? argv[i] : NULL)) continue;
        if (several) kprintf("==> %s <==\n", argv[i]);   /* which file this is */
        if (tail) print_tail(&in, count);
        else print_head(&in, count);
        shell_input_close(&in);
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
        struct shell_input in;
        const char *line;
        size_t length;
        if (!shell_input_open(&in, argv[0], i < argc ? argv[i] : NULL)) continue;
        for (int line_number = 1; shell_input_line(&in, &line, &length); line_number++) {
            if (!line_contains(line, length, word, any_case)) continue;
            found = true;
            if (several) kprintf("%s:", argv[i]);
            if (numbers) kprintf("%d:", line_number);
            print_line(line, length);
        }
        shell_input_close(&in);
    }
    /* Finding nothing counts as failing, so "grep x f && echo yes" works. */
    if (!found) shell_failed();
}

/* ---- wc ------------------------------------------------------------------- */

/* Count the lines, words and bytes of `in`. */
static void count_text(struct shell_input *in, size_t *lines, size_t *words, size_t *bytes) {
    bool in_word = false;                        /* a word may go on in the next piece */
    const char *text;
    size_t length;
    *lines = *words = *bytes = 0;
    while (shell_input_piece(in, &text, &length)) {
        *bytes += length;
        for (size_t i = 0; i < length; i++) {
            if (text[i] == '\n') (*lines)++;
            bool space = text[i] == ' ' || text[i] == '\n' || text[i] == '\t';
            if (!space && !in_word) (*words)++;  /* a word starts here */
            in_word = !space;
        }
    }
}

static void cmd_wc(int argc, char **argv) {
    bool only_lines = argc > 1 && strcmp(argv[1], "-l") == 0;
    int first = only_lines ? 2 : 1;
    size_t total_lines = 0, total_words = 0, total_bytes = 0;
    for (int i = first; i < argc || i == first; i++) {   /* no files: the input */
        const char *name = i < argc ? argv[i] : NULL;
        struct shell_input in;
        if (!shell_input_open(&in, argv[0], name)) continue;
        size_t lines, words, bytes;
        count_text(&in, &lines, &words, &bytes);
        bool cancelled = in.cancelled;
        shell_input_close(&in);
        if (cancelled) return;                   /* a count of half of it says nothing */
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
    struct shell_input in;
    const char *line;
    size_t n;
    if (!shell_input_open(&in, argv[0], argc == 2 ? argv[1] : NULL)) return;
    size_t columns = console_columns();
    size_t page = console_rows() - 1;            /* keep the last row for the prompt */
    size_t rows_left = page;
    while (shell_input_line(&in, &line, &n)) {
        if (rows_left == 0) {
            kprintf("-- more: Space next page, Enter next line, q quit --");
            int key;
            do key = shell_get_key(); while (key != ' ' && key != '\n' && key != 'q' && key != CTRL('c'));
            kprintf("\r                                                     \r");
            if (key == 'q' || key == CTRL('c')) break;
            rows_left = key == ' ' ? page : 1;
        }
        print_line(line, n);
        size_t rows = n == 0 ? 1 : (n + columns - 1) / columns;   /* long lines wrap */
        rows_left = rows_left > rows ? rows_left - rows : 0;
    }
    shell_input_close(&in);
}

const struct command text_commands[] = {
    { "cat",  "cat [-n] [FILE...]",  "print files (-n numbers the lines)",       NEEDS_FILES | READS_INPUT, cmd_cat },
    { "head", "head [-n N] [FILE...]", "print the first N lines (10 if not given)", NEEDS_FILES | READS_INPUT, cmd_head },
    { "tail", "tail [-n N] [FILE...]", "print the last N lines (10 if not given)", NEEDS_FILES | READS_INPUT, cmd_tail },
    { "grep", "grep [-in] WORD [FILE...]", "print the lines that contain WORD", NEEDS_FILES | READS_INPUT, cmd_grep },
    { "wc",   "wc [-l] [FILE...]",   "count lines, words and bytes (-l: lines only)", NEEDS_FILES | READS_INPUT, cmd_wc },
    { "less", "less [FILE]",         "show a file a screen at a time",           NEEDS_FILES | READS_INPUT, cmd_less },
    { NULL, NULL, NULL, NEEDS_FILES, NULL },
};
