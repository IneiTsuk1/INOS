#pragma once
#include <stddef.h>

/* A line editor: arrow keys, history, Tab completion and Ctrl keys. */

#define LINE_MAX 128                /* longest line, with the '\0'          */
#define HISTORY_SIZE 50             /* how many old lines are remembered    */
#define MATCH_MAX 64                /* longest word that Tab can complete   */

/* What line_read ended with. */
enum line_result {
    LINE_OK,                        /* Enter: the line is in `out`          */
    LINE_CANCELLED,                 /* Ctrl+C: forget the line              */
    LINE_END,                       /* Ctrl+D on an empty line              */
};

/* Tab completion. line_read finds the word the cursor is at the end of,
   and calls the completer with it; the completer calls `add` once for
   every complete word that could be meant. */
typedef void (*line_add_fn)(const char *candidate);
typedef void (*line_completer)(const char *word, size_t length, int word_number,
                               line_add_fn add);

/* Show `prompt` and read a line into `out` (LINE_MAX bytes). */
enum line_result line_read(const char *prompt, char *out, line_completer complete);

/* Read a line without showing it (a password: item 71). Only Enter,
   Backspace, Ctrl+U, Ctrl+C and Ctrl+D do anything; the line is not
   kept in the history. */
enum line_result line_read_secret(char *out);

/* Remember a line in the history (empty lines and repeats are skipped). */
void line_history_add(const char *line);

/* History entries are numbered from 1, oldest first, as `history` shows. */
int line_history_first(void);       /* the oldest number still kept         */
int line_history_last(void);        /* the newest number (0 if none)        */
const char *line_history_get(int number);   /* NULL if it is not kept       */
