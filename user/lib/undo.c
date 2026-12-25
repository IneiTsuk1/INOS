/* Undo and redo: see undo.h. */
#include "undo.h"
#include "libc.h"
#include "utf8.h"

#define MOST_CHANGES 1000
#define MOST_BYTES   (16 << 20)     /* one change of the largest text area is half of that at most */

/* At `at`, the first `old_length` bytes of `text` became the rest of them. */
struct change {
    int at, old_length, new_length, cursor, anchor;
    bool typed, linked;             /* linked: one step with the change before it */
    char *text;
};

struct undo {
    struct change *changes;
    int count, room, done;          /* `done` of them are in the text; the rest were taken back */
    size_t bytes;                   /* in all the `text`s */
    bool closed;                    /* the next letter begins a new change */
};

void undo_free(struct undo **u) {
    if (*u == NULL) return;
    for (int i = 0; i < (*u)->count; i++) free((*u)->changes[i].text);
    free((*u)->changes);
    free(*u);
    *u = NULL;
}

/* Forget the changes that were taken back: they do not fit any more. */
static void forget_undone(struct undo *u) {
    while (u->count > u->done) {
        struct change *c = &u->changes[--u->count];
        u->bytes -= (size_t)(c->old_length + c->new_length);
        free(c->text);
    }
}

/* Forget the oldest step, all of it. */
static void forget_oldest(struct undo *u) {
    int n = 0;
    do {
        u->bytes -= (size_t)(u->changes[n].old_length + u->changes[n].new_length);
        free(u->changes[n++].text);
    } while (n < u->count && u->changes[n].linked);
    u->count -= n;
    u->done -= n;
    memmove(u->changes, u->changes + n, (size_t)u->count * sizeof(u->changes[0]));
}

static bool one_character(const char *s, int length) {
    return length > 0 && (int)utf8_after(s, 0) == length;
}

/* Is there a new word after `before`, going from there to `next`? */
static bool new_word(char before, char next) {
    return isspace((unsigned char)before) && !isspace((unsigned char)next);
}

/* Add a letter that was typed or deleted to the change before, if it goes on
   where that ended: a word is one step. */
static bool join(struct undo *u, int at, const char *old, int old_length, const char *new, int new_length) {
    if (u->done == 0 || u->closed) return false;
    struct change *c = &u->changes[u->done - 1];
    int length = c->old_length + c->new_length, more = old_length + new_length, to;
    if (!c->typed || c->linked) return false;
    if (old_length == 0) {                              /* typed, after what was typed */
        if (c->new_length == 0 || at != c->at + c->new_length || new_word(c->text[length - 1], new[0])) return false;
        to = length;
    } else {                                            /* deleted, beside what was deleted */
        if (new_length > 0 || c->new_length > 0) return false;
        if (at + old_length == c->at) to = 0;
        else if (at == c->at) to = length;
        else return false;
        if (new_word(c->text[to == 0 ? 0 : length - 1], old[0])) return false;
    }
    char *longer = realloc(c->text, (size_t)(length + more));
    if (longer == NULL) return false;
    c->text = longer;
    if (to == 0) memmove(longer + more, longer, (size_t)length);
    memcpy(longer + to, old_length ? old : new, (size_t)more);
    if (to == 0) c->at = at;
    c->old_length += old_length;
    c->new_length += new_length;
    u->bytes += (size_t)more;
    return true;
}

/* Room for one more change. */
static bool make_room(struct undo *u) {
    if (u->count < u->room) return true;
    int room = u->room ? u->room * 2 : 16;
    struct change *more = realloc(u->changes, (size_t)room * sizeof(*more));
    if (more == NULL) return false;
    u->changes = more;
    u->room = room;
    return true;
}

bool undo_note(struct undo **where, int at, const char *old, int old_length, const char *new, int new_length,
               int cursor, int anchor, bool typed) {
    if (old_length == new_length && memcmp(old, new, (size_t)old_length) == 0) return false;
    if (*where == NULL && (*where = calloc(1, sizeof(**where))) == NULL) return false;
    struct undo *u = *where;
    forget_undone(u);
    if (typed && (old_length == 0 ? one_character(new, new_length) : one_character(old, old_length)) &&
        join(u, at, old, old_length, new, new_length)) return true;
    while (u->count > 0 && (u->count >= MOST_CHANGES ||
                            u->bytes + (size_t)old_length + (size_t)new_length > MOST_BYTES)) forget_oldest(u);
    struct change c = { at, old_length, new_length, cursor, anchor, typed, false,
                        malloc((size_t)old_length + (size_t)new_length) };
    if (c.text == NULL || !make_room(u)) {
        free(c.text);
        undo_free(where);
        return false;
    }
    memcpy(c.text, old, (size_t)old_length);
    memcpy(c.text + old_length, new, (size_t)new_length);
    u->changes[u->count++] = c;
    u->done = u->count;
    u->bytes += (size_t)old_length + (size_t)new_length;
    u->closed = false;
    return true;
}

void undo_link(struct undo *u) {
    if (u && u->done > 1) u->changes[u->done - 1].linked = true;
}

bool undo_take(struct undo *u, bool redo, struct undo_change *change) {
    if (u == NULL || (redo ? u->done == u->count : u->done == 0)) return false;
    const struct change *c = &u->changes[redo ? u->done : u->done - 1];
    const char *old = c->text, *new = c->text + c->old_length;
    *change = (struct undo_change){
        .at = c->at, .cursor = c->cursor, .anchor = c->anchor,
        .out = redo ? old : new, .out_length = redo ? c->old_length : c->new_length,
        .in = redo ? new : old, .in_length = redo ? c->new_length : c->old_length,
    };
    u->done += redo ? 1 : -1;
    u->closed = true;
    change->more = redo ? u->done < u->count && u->changes[u->done].linked : c->linked;
    return true;
}
