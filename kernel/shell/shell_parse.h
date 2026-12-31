#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "shell.h"

/* How the shell reads a line: into tokens first, and each word into text, with its variables,
   {1..9}, * and ?, just before its command runs. shell.c runs the commands. */

/* A line such as  grep -i "red hat" notes.txt | head -3 > top.txt  is
   first cut into tokens: words, and the operators between commands. */
enum token_kind {
    TOKEN_WORD,
    TOKEN_PIPE,                     /* |   the output of one is the input of the next */
    TOKEN_AND,                      /* &&  run the next only if this one worked       */
    TOKEN_OR,                       /* ||  run the next only if this one failed       */
    TOKEN_THEN,                     /* ;   run the next whatever happened             */
    TOKEN_TO_FILE,                  /* >   output into a file, replacing it            */
    TOKEN_ADD_TO_FILE,              /* >>  output onto the end of a file               */
    TOKEN_FROM_FILE,                /* <   input from a file                           */
    TOKEN_ERRORS_TO_FILE,           /* 2>  errors into a file, replacing it            */
    TOKEN_ADD_ERRORS_TO_FILE,       /* 2>> errors onto the end of a file               */
};

struct token {
    enum token_kind kind;
    const char *source;             /* TOKEN_WORD: where the word starts in the line */
};

#define MAX_TOKENS 64

/* The words of one command, after expansion: argv points into `space`. */
struct words {
    char *argv[MAX_ARGS];
    int argc;
    char space[8192];
    size_t used;
};

/* Cut `line` into tokens, at most MAX_TOKENS. Returns how many, or -1 after printing an error. */
int shell_tokenize(const char *line, struct token *tokens);

/* Is there a command on both sides of each operator that needs it? Prints an error if not. */
bool shell_check_operators(const struct token *tokens, int count);

/* Operators that join two commands, rather than redirect one. */
bool shell_joins_commands(enum token_kind kind);

/* How an operator is written, for error messages. */
const char *shell_operator_name(enum token_kind kind);

/* The text of a word, with the values that variables have now. False after an error. *quoted:
   part of it was in quotes, so it is not expanded further. */
bool shell_word_text(const struct token *t, char *out, size_t size, bool *quoted);

/* Add a word as it is, or all that it expands to. False after an error. */
bool shell_add_word(struct words *w, const char *text, size_t length);
bool shell_expand_word(struct words *w, const char *word);

/* ---- shell.c has these for it ---- */

/* $?, and whether there is a file system to look for names in. */
int shell_last_status(void);
bool shell_files_ready(void);
