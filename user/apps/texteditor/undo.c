#include "undo.h"
#include "libc.h"

#define MOST_CHANGES 1000

/* At `at`, `old` was replaced by `new`. */
struct change { size_t at, old_length, new_length; char *old, *new; };
static struct change changes[MOST_CHANGES];
static int count, done;                 /* `done` of them are in the text; the rest were undone */
static char *now;
static size_t length;

static void forget(int from) {
    for (int i = from; i < count; i++) {
        free(changes[i].old);
        free(changes[i].new);
    }
    count = from;
    if (done > count) done = count;
}

void undo_start(const char *text) {
    forget(0);
    free(now);
    now = strdup(text);
    length = now ? strlen(now) : 0;
}

/* Typing: add it to the change before, if it goes on where that ended. */
static bool join(size_t at, size_t gone, const char *new, size_t added) {
    if (done == 0 || gone > 0 || added != 1) return false;
    struct change *c = &changes[done - 1];
    if (c->old_length > 0 || at != c->at + c->new_length || c->new_length == 0) return false;
    if (isspace((unsigned char)c->new[c->new_length - 1]) && !isspace((unsigned char)*new)) return false;   /* word by word */
    char *longer = realloc(c->new, c->new_length + 1);
    if (longer == NULL) return false;
    longer[c->new_length++] = *new;
    c->new = longer;
    return true;
}

void undo_note(const char *text) {
    size_t n = strlen(text), start = 0, end = 0, least = n < length ? n : length;
    if (now == NULL) return;
    while (start < least && text[start] == now[start]) start++;
    while (end < least - start && text[n - 1 - end] == now[length - 1 - end]) end++;
    size_t gone = length - start - end, added = n - start - end;
    if (gone == 0 && added == 0) return;
    forget(done);                               /* what was undone cannot come back now */
    if (!join(start, gone, text + start, added)) {
        if (count == MOST_CHANGES) {
            free(changes[0].old);
            free(changes[0].new);
            memmove(changes, changes + 1, sizeof(changes) - sizeof(changes[0]));
            count--;
        }
        struct change c = { start, gone, added, malloc(gone + 1), malloc(added + 1) };
        if (c.old == NULL || c.new == NULL) {
            free(c.old);
            free(c.new);
            undo_start(text);                   /* out of memory: from here on, then */
            return;
        }
        memcpy(c.old, now + start, gone);
        memcpy(c.new, text + start, added);
        changes[count++] = c;
        done = count;
    }
    char *copy = realloc(now, n + 1);
    if (copy == NULL) {
        undo_start(text);
        return;
    }
    now = copy;
    memcpy(now, text, n + 1);
    length = n;
}

const char *undo_step(bool redo, int *from, int *to) {
    if (now == NULL || (redo ? done == count : done == 0)) return NULL;
    const struct change *c = &changes[redo ? done : done - 1];
    size_t out = redo ? c->old_length : c->new_length, in = redo ? c->new_length : c->old_length;
    char *next = malloc(length - out + in + 1);
    if (next == NULL) return NULL;
    memcpy(next, now, c->at);
    memcpy(next + c->at, redo ? c->new : c->old, in);
    memcpy(next + c->at + in, now + c->at + out, length - c->at - out + 1);
    free(now);
    now = next;
    length = length - out + in;
    done += redo ? 1 : -1;
    *from = (int)c->at;
    *to = (int)(c->at + in);
    return now;
}
