#include <stdbool.h>
#include "line.h"
#include "keyboard.h"
#include "console.h"
#include "print.h"
#include "serial.h"
#include "string.h"

/* ---- History ------------------------------------------------------------ */

/* A ring of the last HISTORY_SIZE lines. Line number n is in slot
   (n - 1) % HISTORY_SIZE, while n is one of the newest HISTORY_SIZE. */
static char history[HISTORY_SIZE][LINE_MAX];
static int history_total;           /* how many lines were ever added */

int line_history_last(void) {
    return history_total;
}

int line_history_first(void) {
    return history_total > HISTORY_SIZE ? history_total - HISTORY_SIZE + 1 : 1;
}

const char *line_history_get(int number) {
    if (number < line_history_first() || number > history_total) return NULL;
    return history[(number - 1) % HISTORY_SIZE];
}

void line_history_add(const char *line) {
    if (line[0] == '\0') return;
    const char *last = line_history_get(history_total);
    if (last && strcmp(last, line) == 0) return;     /* the same again */
    size_t length = strlen(line);
    if (length >= LINE_MAX) length = LINE_MAX - 1;
    char *slot = history[history_total % HISTORY_SIZE];
    memcpy(slot, line, length);
    slot[length] = '\0';
    history_total++;
}

/* ---- The line being edited ---------------------------------------------- */

static const char *prompt;
static char text[LINE_MAX];
static size_t length;               /* characters in text                     */
static size_t cursor;               /* where the next typed character goes    */
static size_t shown;                /* characters drawn after the prompt      */
static size_t limit;                /* longest line that fits on one row      */

/* While a line is being edited, it is drawn on the screen only. The
   serial port gets the finished line once, when Enter is pressed, so a
   log of the session stays readable. Once someone types on the serial
   port (item 51), they need to see what they type there: then each
   redraw goes to it too, as terminal codes. */
static void put(char c) {
    console_putc(c);
}

static void put_string(const char *s) {
    while (*s) put(*s++);
}

static void serial_string(const char *s) {
    while (*s) serial_putc(*s++);
}

/* Draw the prompt and the line again, and put the cursor back where it
   belongs. Simple, and fast enough: a line is at most one row. */
static void redraw(void) {
    put('\r');
    put_string(prompt);
    for (size_t i = 0; i < length; i++) put(text[i]);
    size_t drawn = length;
    while (drawn < shown) { put(' '); drawn++; }     /* rub out leftovers */
    while (drawn > cursor) { put('\b'); drawn--; }   /* back to the cursor */
    shown = length;
    if (serial_input_seen()) {
        serial_putc('\r');
        serial_string(prompt);
        for (size_t i = 0; i < length; i++) serial_putc(text[i]);
        serial_string("\x1b[K");                       /* clear to the end of the row */
        for (size_t i = cursor; i < length; i++) serial_putc('\b');
    }
}

/* Put `s` (n characters) into the line at the cursor. */
static void insert(const char *s, size_t n) {
    if (length + n > limit) n = limit - length;
    memmove(text + cursor + n, text + cursor, length - cursor);
    memcpy(text + cursor, s, n);
    length += n;
    cursor += n;
}

/* Remove the character at position `at`. */
static void erase(size_t at) {
    memmove(text + at, text + at + 1, length - at - 1);
    length--;
}

/* Replace the whole line with `s`. */
static void set_text(const char *s) {
    length = cursor = 0;
    insert(s, strlen(s));
}

/* ---- Tab completion ----------------------------------------------------- */

static char matches[32][MATCH_MAX];
static int match_count;
static const char *match_word;
static size_t match_length;

static void add_match(const char *candidate) {
    if (match_count == 32 || strlen(candidate) >= MATCH_MAX) return;
    if (strncmp(candidate, match_word, match_length) != 0) return;
    for (int i = 0; i < match_count; i++) {
        if (strcmp(matches[i], candidate) == 0) return;   /* already there */
    }
    memcpy(matches[match_count++], candidate, strlen(candidate) + 1);
}

static void complete(line_completer completer) {
    if (completer == NULL) return;
    /* The word ends at the cursor and starts after the last space before it. */
    size_t start = cursor;
    while (start > 0 && text[start - 1] != ' ') start--;
    int word_number = 0;                       /* 0: the command's name */
    for (size_t i = 0; i < start; i++) {
        if (text[i] != ' ' && (i == 0 || text[i - 1] == ' ')) word_number++;
    }
    char word[MATCH_MAX];
    match_length = cursor - start;
    if (match_length >= MATCH_MAX) return;
    memcpy(word, text + start, match_length);
    word[match_length] = '\0';
    match_word = word;
    match_count = 0;
    completer(word, match_length, word_number, add_match);
    if (match_count == 0) return;

    /* How much do all the matches have in common? */
    size_t common = strlen(matches[0]);
    for (int i = 1; i < match_count; i++) {
        size_t j = 0;
        while (j < common && matches[i][j] == matches[0][j]) j++;
        common = j;
    }
    if (common > match_length) {
        insert(matches[0] + match_length, common - match_length);
        /* One match that is not a directory: the word is finished. */
        if (match_count == 1 && matches[0][common - 1] != '/') insert(" ", 1);
        redraw();
    } else if (match_count > 1) {
        /* Nothing more in common: show the choices, then the line again. */
        put('\n');
        for (int i = 0; i < match_count; i++) {
            put_string(matches[i]);
            put_string("  ");
        }
        put('\n');
        shown = 0;
        redraw();
    }
}

/* ---- Ctrl+R: search the history ------------------------------------------ */

static bool contains(const char *haystack, const char *needle) {
    size_t n = strlen(needle);
    for (; *haystack; haystack++) {
        if (strncmp(haystack, needle, n) == 0) return true;
    }
    return n == 0;
}

/* The newest history line at or before `from` that contains `query`. */
static int search_from(int from, const char *query) {
    for (int n = from; n >= line_history_first(); n--) {
        if (contains(line_history_get(n), query)) return n;
    }
    return 0;
}

/* Returns true if the found line should be run straight away. */
static bool reverse_search(void) {
    char query[32];
    size_t query_length = 0;
    query[0] = '\0';
    int found = 0;
    size_t drawn = 0;
    for (;;) {
        const char *match = found ? line_history_get(found) : "";
        /* Draw "(search) 'query': match" over the current row. */
        put_string("\r(search) '");
        put_string(query);
        put_string("': ");
        put_string(match);
        size_t now = 13 + query_length + strlen(match);
        for (size_t i = now; i < drawn; i++) put(' ');
        for (size_t i = now; i < drawn; i++) put('\b');
        drawn = now;

        int key = keyboard_getchar();
        if (key >= ' ' && key <= '~' && query_length < sizeof(query) - 1) {
            query[query_length++] = key;
            query[query_length] = '\0';
            found = search_from(found ? found : line_history_last(), query);
        } else if (key == '\b' && query_length > 0) {
            query[--query_length] = '\0';
            found = search_from(line_history_last(), query);
        } else if (key == CTRL('r') && found) {
            int older = search_from(found - 1, query);
            if (older) found = older;              /* stay on the last match */
        } else if (key == '\n' || key == CTRL('c') || key == 27 || key >= 0x80) {
            /* Leave search mode: Enter runs the match, Ctrl+C and Esc
               forget it, any other key keeps it for editing. */
            bool cancel = key == CTRL('c') || key == 27;
            set_text(cancel || !found ? "" : line_history_get(found));
            put('\r');
            for (size_t i = 0; i < drawn; i++) put(' ');
            shown = 0;
            redraw();
            return key == '\n' && found;
        }
    }
}

/* ---- Reading a line ----------------------------------------------------- */

enum line_result line_read(const char *the_prompt, char *out, line_completer completer) {
    prompt = the_prompt;
    length = cursor = shown = 0;
    size_t columns = console_columns();
    size_t prompt_length = strlen(prompt);
    limit = columns > prompt_length + 2 ? columns - prompt_length - 2 : 10;
    if (limit > LINE_MAX - 1) limit = LINE_MAX - 1;

    int browsing = line_history_last() + 1;    /* history line shown; last+1 is "new" */
    char draft[LINE_MAX];                      /* what was typed before pressing Up */
    draft[0] = '\0';

    put_string(prompt);
    if (serial_input_seen()) serial_string(prompt);  /* the serial side sees it as it is typed */
    console_show_cursor(true);
    enum line_result result;
    for (;;) {
        int key = keyboard_getchar();
        if (key == '\n') {
            result = LINE_OK;
            break;
        } else if (key >= ' ' && key <= '~') {
            char c = key;
            insert(&c, 1);
        } else if (key == '\b') {
            if (cursor > 0) erase(--cursor);
        } else if (key == KEY_DELETE || key == CTRL('d')) {
            if (key == CTRL('d') && length == 0) {
                result = LINE_END;
                break;
            }
            if (cursor < length) erase(cursor);
        } else if (key == KEY_LEFT) {
            if (cursor > 0) cursor--;
        } else if (key == KEY_RIGHT) {
            if (cursor < length) cursor++;
        } else if (key == KEY_HOME || key == CTRL('a')) {
            cursor = 0;
        } else if (key == KEY_END || key == CTRL('e')) {
            cursor = length;
        } else if (key == CTRL('u')) {                 /* clear the line */
            length = cursor = 0;
        } else if (key == KEY_UP || key == KEY_DOWN) {
            int next = browsing + (key == KEY_UP ? -1 : 1);
            if (next < line_history_first() || next > line_history_last() + 1) continue;
            if (browsing == line_history_last() + 1) {           /* leaving the new line */
                memcpy(draft, text, length);
                draft[length] = '\0';
            }
            browsing = next;
            set_text(browsing == line_history_last() + 1 ? draft : line_history_get(browsing));
        } else if (key == KEY_PAGE_UP || key == KEY_PAGE_DOWN) {
            /* Look back through earlier output, one line at a time: hold
               the key down and the keyboard's repeat scrolls smoothly.
               The next key that changes the line returns to the live screen. */
            console_scroll_view(key == KEY_PAGE_UP ? 1 : -1);
            continue;
        } else if (key == '\t') {
            complete(completer);
            continue;                                  /* complete() redraws */
        } else if (key == CTRL('l')) {
            console_clear();
            shown = 0;
        } else if (key == CTRL('c')) {
            put_string("^C");
            result = LINE_CANCELLED;
            break;
        } else if (key == CTRL('r')) {
            if (reverse_search()) {
                result = LINE_OK;
                break;
            }
            continue;
        } else {
            continue;                                  /* a key we do not use */
        }
        redraw();
    }
    console_show_cursor(false);
    put('\n');
    text[length] = '\0';
    if (serial_input_seen()) {
        /* It is on the serial side already, perhaps not from the start
           if this line's first key came from there: draw it whole. */
        serial_putc('\r');
        serial_string(prompt);
        serial_string(text);
        serial_string(result == LINE_CANCELLED ? "^C\x1b[K\n" : "\x1b[K\n");
    } else {
        serial_string(prompt);                   /* the finished line, for the log */
        serial_string(text);
        serial_string(result == LINE_CANCELLED ? "^C\n" : "\n");
    }
    memcpy(out, text, length);
    out[result == LINE_OK ? length : 0] = '\0';
    return result;
}

/* ---- Reading a secret ----------------------------------------------------- */

enum line_result line_read_secret(char *out) {
    size_t n = 0;
    enum line_result result;
    for (;;) {
        int key = keyboard_getchar();
        if (key == '\n') {
            result = LINE_OK;
            break;
        } else if (key >= ' ' && key <= '~') {
            if (n < LINE_MAX - 1) out[n++] = (char)key;
        } else if (key == '\b') {
            if (n > 0) n--;
        } else if (key == CTRL('u')) {
            n = 0;
        } else if (key == CTRL('c')) {
            result = LINE_CANCELLED;
            break;
        } else if (key == CTRL('d') && n == 0) {
            result = LINE_END;
            break;
        }
    }
    /* Only the end of the line shows, on the screen and the serial log:
       never what was typed, nor how long it was. */
    put('\n');
    serial_string("\n");
    out[result == LINE_OK ? n : 0] = '\0';
    return result;
}
