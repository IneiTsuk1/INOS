/* Undo and redo for a text: what changed from one text to the next. */
#pragma once
#include <stdbool.h>
#include <stddef.h>

/* The text as it is now, from here on, with nothing to undo. */
void undo_start(const char *text);
/* It has become this: remember what changed. Letters typed one after another
   are one change. */
void undo_note(const char *text);
/* Take the last change back, or (redo) make it again. The whole text, which
   stays ours, and what part of it to select; NULL: there is nothing. */
const char *undo_step(bool redo, int *from, int *to);
