/* Ready-made dialogs for the toolkit (ui.h). Each opens its window over
   `owner` (NULL: it is on its own), and returns once it is closed. Until
   then `owner` gets no keys and no mouse. Escape and the close box cancel. */
#pragma once
#include "ui.h"

/* A question, with up to 4 buttons: the number of the one pressed, from 0,
   or -1 if it was cancelled. The last button has the keys at first, so put
   the usual answer there. */
int dialog_ask(struct ui *owner, const char *title, const char *text, const char *const *buttons, int count);

/* Something to know, with an OK button. */
void dialog_message(struct ui *owner, const char *title, const char *text);

/* For what cannot be undone: "Cancel", which has the keys, or `yes`, such as
   "Delete". True for that. */
bool dialog_confirm(struct ui *owner, const char *title, const char *text, const char *yes);

/* A line of text. `value` has what is there at first. */
bool dialog_input(struct ui *owner, const char *title, const char *text, char *value, size_t size);

/* The same for a password: it shows stars. Wipe `password` after use. */
bool dialog_password(struct ui *owner, const char *title, const char *text, char *password, size_t size);

/* Choose a file that is there, or a name to save as (this asks before
   something is replaced). `path` (PATH_MAX bytes) has the file or
   directory to begin at, or "" for the current one; and then the answer,
   from the root. */
bool dialog_open_file(struct ui *owner, const char *title, char *path);
bool dialog_save_file(struct ui *owner, const char *title, char *path);
