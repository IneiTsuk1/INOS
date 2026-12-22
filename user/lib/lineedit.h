/* Reading a line with editing, for programs on a terminal window: arrow
   keys, Home and End, history (up and down, Ctrl+R to search), Tab
   completion, and Ctrl+A E K L U W. The text console's own line editor (the
   kernel's line.c) does the same there. */
#pragma once
#include <stdbool.h>
#include <stddef.h>

enum line_result {
    LINE_OK,                        /* Enter */
    LINE_CANCELLED,                 /* Ctrl+C: forget the line */
    LINE_END,                       /* Ctrl+D on an empty line, or the terminal has gone */
};

/* Tab completion: call `add` for each whole word that `word` could become.
   `word_number` is 0 for the first word of the line. */
typedef void (*line_add_fn)(const char *candidate);
typedef void (*line_completer)(const char *word, int word_number, line_add_fn add);

/* Can standard input be read a key at a time? Not on the text console. */
bool line_can_edit(void);

/* Show `prompt` (on standard error) and read a line into `out`, without its
   '\n'. `completer` may be NULL. */
enum line_result line_edit(const char *prompt, char *out, size_t size, line_completer completer);

/* Remember a line: empty ones and repeats are skipped. */
void line_history_add(const char *line);
