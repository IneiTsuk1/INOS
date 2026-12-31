/* Undo and redo for one text: the changes made to it, not the text itself.
   The toolkit keeps one of these for each text box and area (ui_text.c). */
#pragma once
#include <stdbool.h>

struct undo;                        /* NULL: nothing was changed yet */

/* At `at`, `old_length` bytes are about to become `new_length` others.
   `cursor` and `anchor` are where they were before. `typed`: with a key, and
   so perhaps one step with the letters before it. False if nothing was
   noted: it changes nothing, or there is no memory (then all is forgotten,
   because the older changes do not fit the text any more). */
bool undo_note(struct undo **u, int at, const char *old, int old_length, const char *new, int new_length,
               int cursor, int anchor, bool typed);
/* The last change and the one before it are one step. */
void undo_link(struct undo *u);

/* What to do to take the last change back, or (redo) to make it again. */
struct undo_change {
    int at;
    const char *out, *in;           /* `out` is there now, and becomes `in`: these stay ours, */
    int out_length, in_length;      /* and are valid until the next call */
    int cursor, anchor;             /* where they were before the change was made */
    bool more;                      /* the step has another change: ask again */
};
bool undo_take(struct undo *u, bool redo, struct undo_change *change);

void undo_free(struct undo **u);
