/* Editing text, in a box of one line or an area of many: see ui.h. The
   selected part is between the cursor and the anchor, whichever is first.
   Both are byte positions, always between two characters. */
#include "ui_internal.h"
#include "undo.h"

#define CTRL_KEY(c) ((c) & 0x1F)
#define INSET 5                     /* pixels between the edge and the text */

const char *ui_text(const struct ui_widget *w) {
    if (w->kind == UI_TEXTAREA) return w->area ? w->area : "";
    return w->text;
}

static int length_of(const struct ui_widget *w) {
    return w->kind == UI_TEXTAREA ? w->area_length : (int)strlen(w->text);
}

bool ui_text_can_edit(const struct ui_widget *w) {
    return !w->read_only && !w->disabled;
}

/* The selected part: false if there is none. */
static bool selection(const struct ui_widget *w, int *from, int *to) {
    int n = length_of(w), a = w->anchor > n ? n : w->anchor;
    *from = a < w->cursor ? a : w->cursor;
    *to = a < w->cursor ? w->cursor : a;
    return *from < *to;
}

static void put_cursor(struct ui_widget *w, int at, bool selecting) {
    w->cursor = at;
    if (!selecting) w->anchor = at;
}

static void show_cursor(struct ui_widget *w);

/* ---- Changing it ---------------------------------------------------------------- */

/* Make room for `n` bytes and a '\0' in a text area. */
static bool make_room(struct ui_widget *w, int n) {
    if (n < w->area_room) return true;
    int room = w->area_room ? w->area_room : 256;
    while (room <= n) room *= 2;
    char *bigger = realloc(w->area, (size_t)room);
    if (bigger == NULL) return false;
    if (w->area == NULL) bigger[0] = '\0';
    w->area = bigger;
    w->area_room = room;
    return true;
}

/* How a change is remembered, to take it back later. */
enum note { NOT_NOTED, NOTED, TYPED };          /* TYPED: with a key; a word of those is one step */

/* Put `n` bytes in the place of what is between `from` and `to`: as many as
   fit, in whole characters. The cursor goes after them. False if there is
   nothing to take back. */
static bool replace(struct ui_widget *w, int from, int to, const char *bytes, size_t n, enum note note) {
    int length = length_of(w), most = w->kind == UI_TEXTAREA ? UI_AREA_MAX : UI_TEXT_MAX - 1;
    size_t room = (size_t)(most - (length - (to - from)));
    if (n > room) {
        n = room;
        while (n > 0 && ((unsigned char)bytes[n] & 0xC0) == 0x80) n--;
    }
    if (w->kind == UI_TEXTAREA && !make_room(w, length - (to - from) + (int)n)) return false;
    char *text = w->kind == UI_TEXTAREA ? w->area : w->text;
    /* Nothing keeps a password. */
    bool noted = note != NOT_NOTED && !w->secret &&
                 undo_note(&w->undo, from, text + from, to - from, bytes, (int)n, w->cursor, w->anchor, note == TYPED);
    memmove(text + from + n, text + to, (size_t)(length - to + 1));
    memcpy(text + from, bytes, n);
    if (w->kind == UI_TEXTAREA) w->area_length = length - (to - from) + (int)n;
    w->edited = true;
    put_cursor(w, from + (int)n, false);
    return noted;
}

/* Take the last step back, or make it again. False if there is none. */
static bool take_back(struct ui_widget *w, bool redo) {
    struct undo_change c;
    bool did = false;
    if (!ui_text_can_edit(w)) return false;
    do {
        if (!undo_take(w->undo, redo, &c)) break;
        /* A program may have written in `text` by itself: then none of it fits. */
        int length = length_of(w);
        if (c.at > length || c.out_length > length - c.at || memcmp(ui_text(w) + c.at, c.out, (size_t)c.out_length) != 0) {
            undo_free(&w->undo);
            break;
        }
        replace(w, c.at, c.at + c.out_length, c.in, (size_t)c.in_length, NOT_NOTED);
        if (!redo) {
            w->cursor = c.cursor;
            w->anchor = c.anchor;
        }
        did = true;
    } while (c.more);
    w->want_x = -1;
    show_cursor(w);
    return did;
}

bool ui_text_undo(struct ui_widget *w, bool redo) {
    bool did = take_back(w, redo);
    w->edited = false;                          /* the program knows */
    return did;
}

void ui_text_replace(struct ui_widget *w, int from, int to, const char *text) {
    int n = length_of(w);
    if (from < 0) from = 0;
    if (to > n) to = n;
    if (from > to) return;
    replace(w, from, to, text, strlen(text), NOTED);
    w->edited = false;
    w->want_x = -1;
    show_cursor(w);
}

void ui_text_forget(struct ui_widget *w) {
    undo_free(&w->undo);
}

/* Text from another program, in the place of what is between two places.
   False if there is nothing to take back. */
static bool insert(struct ui_widget *w, int from, int to, const char *text, size_t length) {
    if (!ui_text_can_edit(w) || length == 0) return false;
    /* Only what can be typed: a '\0' would end the text early, and a box
       has one line. */
    char *clean = malloc(length);
    if (clean == NULL) return false;
    size_t n = 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\r') continue;
        bool keep = (c >= ' ' && c != 0x7F) || (w->kind == UI_TEXTAREA && (c == '\n' || c == '\t'));
        clean[n++] = keep ? (char)c : ' ';
    }
    bool noted = replace(w, from, to, clean, n, NOTED);
    free(clean);
    w->want_x = -1;
    show_cursor(w);
    return noted;
}

void ui_text_paste(struct ui_widget *w, const char *text, size_t length) {
    int from, to;
    selection(w, &from, &to);
    insert(w, from, to, text, length);
}

void ui_text_drop(struct ui_widget *w, int at, const char *text, size_t length, bool move) {
    int from, to;
    bool moved = false;
    if (!ui_text_can_edit(w)) return;
    if (move && selection(w, &from, &to)) {
        if (at >= from && at <= to) return;     /* where it was */
        moved = replace(w, from, to, "", 0, NOTED);
        if (at > to) at -= to - from;
    }
    if (insert(w, at, at, text, length) && moved) undo_link(w->undo);
    w->anchor = at;                             /* it is selected where it is now */
}

void ui_text_set(struct ui_widget *w, const char *text) {
    ui_text_forget(w);
    replace(w, 0, length_of(w), text, strlen(text), NOT_NOTED);
    if (w->kind == UI_TEXTAREA) put_cursor(w, 0, false);    /* from its first line */
    w->top = w->left = 0;
    w->want_x = -1;
    w->edited = false;
}

/* ---- Lines of a text area ----------------------------------------------------------- */

static int rows_shown(const struct ui_widget *w) {
    int n = (w->h - 6) / UI_LINE_H;
    return n > 0 ? n : 1;
}

int ui_text_rows(const struct ui_widget *w) {
    return rows_shown(w);
}

int ui_text_lines(const struct ui_widget *w) {
    int lines = 1;
    const char *text = ui_text(w), *end = text + length_of(w);
    for (const char *p = text; (p = memchr(p, '\n', (size_t)(end - p))) != NULL; p++) lines++;
    return lines;
}

/* Which line is `at` on, and where does that begin? */
static int line_of(const struct ui_widget *w, int at, int *start) {
    const char *text = ui_text(w), *p = text;
    int line = 0;
    for (const char *end = text + at, *q; (q = memchr(p, '\n', (size_t)(end - p))) != NULL; p = q + 1) line++;
    *start = (int)(p - text);
    return line;
}

/* Where line `line` begins; the last one's start if there are fewer. */
static int start_of(const struct ui_widget *w, int line) {
    const char *text = ui_text(w), *p = text, *end = text + length_of(w), *q;
    while (line-- > 0 && (q = memchr(p, '\n', (size_t)(end - p))) != NULL) p = q + 1;
    return (int)(p - text);
}

static int end_of(const struct ui_widget *w, int start) {
    const char *text = ui_text(w), *q = memchr(text + start, '\n', (size_t)(length_of(w) - start));
    return q ? (int)(q - text) : length_of(w);
}

static int room_across(const struct ui_widget *w) {
    return w->w - 2 * INSET - (w->kind == UI_TEXTAREA ? UI_BAR_W : 0);
}

/* ---- Where the cursor is, in pixels --------------------------------------------------- */

/* What a text box shows: its text, or for a password a star for each
   character. `at` becomes a position in that. */
static const char *shown_text(const struct ui_widget *w, char stars[UI_TEXT_MAX], size_t *at) {
    if (!w->secret) return w->text;
    size_t n = utf8_count(w->text, strlen(w->text));
    *at = utf8_count(w->text, *at);
    memset(stars, '*', n);
    stars[n] = '\0';
    return stars;
}

/* From the start of its line. */
static int x_of(const struct ui_widget *w, int place) {
    char stars[UI_TEXT_MAX];
    int start = 0;
    size_t at = (size_t)place;
    if (w->kind == UI_TEXTAREA) {
        line_of(w, place, &start);
        return font_width_of(ui_text(w) + start, at - (size_t)start, theme()->text_size);
    }
    const char *shown = shown_text(w, stars, &at);
    return font_width_of(shown, at, theme()->text_size);
}

static int cursor_x(const struct ui_widget *w) {
    return x_of(w, w->cursor);
}

/* Scroll so that the cursor is in view. */
static void show_cursor(struct ui_widget *w) {
    int x = cursor_x(w), room = room_across(w) - 2, start;
    if (x < w->left) w->left = x > 40 ? x - 40 : 0;
    if (x > w->left + room) w->left = x - room;
    if (w->kind != UI_TEXTAREA) return;
    int line = line_of(w, w->cursor, &start), rows = rows_shown(w);
    if (line < w->top) w->top = line;
    if (line >= w->top + rows) w->top = line - rows + 1;
}

void ui_text_select(struct ui_widget *w, int from, int to) {
    int n = length_of(w);
    w->anchor = from < 0 ? 0 : from > n ? n : from;
    w->cursor = to < 0 ? 0 : to > n ? n : to;
    w->want_x = -1;
    show_cursor(w);
}

/* ---- Drawing ------------------------------------------------------------------------------ */

/* One line, `n` bytes long, `h` high at `y`. What is between `from` and
   `to` is selected. */
static void draw_line(struct canvas *c, int left, int y, int h, const char *line, int n, int from, int to,
                      bool to_the_end, bool focused, uint32_t ink) {
    const struct theme *th = theme();
    int size = th->text_size, ty = y + (h - font_height(size)) / 2;
    font_draw_part(c, -left, ty, line, (size_t)n, ink, size);
    if (from < 0) from = 0;
    if (to > n) to = n;
    if (from > to || (from == to && !to_the_end)) return;
    /* The whole line once more, in other colours, on just the part of the
       canvas that is selected: each letter stays where it was. */
    int x0 = font_width_of(line, (size_t)from, size) - left;
    int x1 = font_width_of(line, (size_t)to, size) - left + (to_the_end ? 6 : 0);
    if (x0 < 0) x0 = 0;
    if (x1 > c->width) x1 = c->width;
    if (x1 <= x0) return;
    struct canvas part = canvas_part(c, x0, y, x1 - x0, h);
    canvas_fill(&part, 0, 0, part.width, part.height, focused ? th->accent : th->pressed);
    font_draw_part(&part, -left - x0, ty - y, line, (size_t)n, focused ? th->accent_ink : ink, size);
}

void ui_text_draw(struct canvas *c, struct ui_widget *w, bool focused) {
    const struct theme *th = theme();
    uint32_t ink = w->disabled ? th->dim : th->ink;
    int from, to;
    selection(w, &from, &to);
    struct canvas in = canvas_part(c, w->x + INSET, w->y + 1, room_across(w), w->h - 2);
    if (in.width <= 0 || in.height <= 0) return;
    if (w->kind == UI_TEXTBOX) {
        char stars[UI_TEXT_MAX];
        size_t first = (size_t)from, last = (size_t)to;
        shown_text(w, stars, &first);
        const char *shown = shown_text(w, stars, &last);
        /* It may have been cut shorter, or be wider now. */
        int most = font_width(shown, th->text_size) + 2 - room_across(w);
        if (w->left > most) w->left = most > 0 ? most : 0;
        show_cursor(w);
        draw_line(&in, w->left, 0, in.height, shown, (int)strlen(shown), (int)first, (int)last, false, focused, ink);
        int high = font_height(th->text_size);
        if (focused) canvas_fill(&in, cursor_x(w) - w->left, (in.height - high) / 2, 1, high, ink);
        if (w->drop_at) canvas_fill(&in, x_of(w, w->drop_at - 1) - w->left, (in.height - high) / 2, 2, high, th->accent);
        return;
    }
    const char *text = ui_text(w);
    int start = start_of(w, w->top), rows = rows_shown(w), cursor_start;
    int cursor_line = line_of(w, w->cursor, &cursor_start);
    int drop_line = w->drop_at ? line_of(w, w->drop_at - 1, &cursor_start) : -1;
    for (int row = 0; row < rows + 1; row++) {
        int end = end_of(w, start), y = 2 + row * UI_LINE_H;
        /* A selected line break shows as a little more than the text. */
        bool past = from <= end && to > end;
        if (from <= end && to >= start) {
            draw_line(&in, w->left, y, UI_LINE_H, text + start, end - start, from - start, to - start, past, focused, ink);
        } else {
            draw_line(&in, w->left, y, UI_LINE_H, text + start, end - start, 0, 0, false, focused, ink);
        }
        if (focused && w->top + row == cursor_line) {
            canvas_fill(&in, cursor_x(w) - w->left, y + 1, 1, UI_LINE_H - 2, ink);
        }
        if (w->top + row == drop_line) {
            canvas_fill(&in, x_of(w, w->drop_at - 1) - w->left, y + 1, 2, UI_LINE_H - 2, th->accent);
        }
        if (end == length_of(w)) break;
        start = end + 1;
    }
}

/* ---- The mouse ------------------------------------------------------------------------------- */

int ui_text_at(const struct ui_widget *w, int x, int y) {
    int size = theme()->text_size, at;
    x -= w->x + INSET - w->left;
    if (w->kind == UI_TEXTAREA) {
        int row = (y - w->y - 3) / UI_LINE_H - (y < w->y + 3);
        int line = w->top + row, start = start_of(w, line < 0 ? 0 : line);
        at = start + (int)font_position_in(ui_text(w) + start, (size_t)(end_of(w, start) - start), x, size);
    } else {
        char stars[UI_TEXT_MAX];
        size_t none = 0;
        const char *shown = shown_text(w, stars, &none);
        size_t n = font_position(shown, x, size);
        at = (int)n;
        if (w->secret) for (at = 0; n > 0; n--) at = (int)utf8_after(w->text, (size_t)at);
    }
    return at;
}

void ui_text_press(struct ui_widget *w, int x, int y, bool more) {
    put_cursor(w, ui_text_at(w, x, y), more);
    w->want_x = -1;
    show_cursor(w);
}

bool ui_text_in_selection(const struct ui_widget *w, int at) {
    int from, to;
    return !w->secret && selection(w, &from, &to) && at >= from && at < to;
}

bool ui_text_drag(struct ui *ui, const struct ui_widget *w) {
    int from, to;
    if (w->secret || !selection(w, &from, &to)) return false;
    char label[40];                             /* its first words */
    const char *text = ui_text(w) + from;
    size_t n = 0, length = (size_t)(to - from);
    for (size_t next; n < length && text[n] != '\n' && (next = utf8_after(text, n)) <= length && next < 32; ) n = next;
    snprintf(label, sizeof(label), "%.*s%s", (int)n, text, n < length ? "\xE2\x80\xA6" : "");
    return drag_start(ui->window, DRAG_TEXT, text, length, label) == 0;
}

static bool in_word(char c) {
    return (c & 0x80) || isalnum((unsigned char)c) || c == '_';
}

void ui_text_select_word(struct ui_widget *w) {
    const char *text = ui_text(w);
    int from = w->cursor, to = w->cursor;
    if (w->secret) return;                      /* its words are nobody's business */
    while (from > 0 && in_word(text[from - 1])) from--;
    while (in_word(text[to])) to++;
    w->anchor = from;
    w->cursor = to;
}

/* ---- Keys --------------------------------------------------------------------------------------- */

/* The start of the word before `at`, or the end of the one after it. */
static int word_from(const struct ui_widget *w, int at, int way) {
    const char *text = ui_text(w);
    int n = length_of(w);
    if (way < 0) {
        while (at > 0 && !in_word(text[at - 1])) at--;
        while (at > 0 && in_word(text[at - 1])) at--;
    } else {
        while (at < n && !in_word(text[at])) at++;
        while (at < n && in_word(text[at])) at++;
    }
    return at;
}

/* `by` lines up or down, keeping to the same place across. */
static int lines_from(struct ui_widget *w, int by) {
    int start, line = line_of(w, w->cursor, &start) + by;
    if (w->want_x < 0) w->want_x = cursor_x(w);
    if (line < 0) return 0;
    if (line >= ui_text_lines(w)) return length_of(w);
    start = start_of(w, line);
    return start + (int)font_position_in(ui_text(w) + start, (size_t)(end_of(w, start) - start), w->want_x,
                                         theme()->text_size);
}

static void copy(struct ui *ui, const struct ui_widget *w) {
    int from, to;
    if (!w->secret && selection(w, &from, &to)) clipboard_copy(ui->window, ui_text(w) + from, (size_t)(to - from));
}

bool ui_text_key(struct ui *ui, struct ui_widget *w, int key, int modifiers) {
    bool shift = modifiers & INPUT_SHIFT, ctrl = modifiers & INPUT_CTRL, area = w->kind == UI_TEXTAREA;
    int n = length_of(w), from, to, start = 0;
    const char *text = ui_text(w);
    if (w->cursor > n) put_cursor(w, n, false);
    bool selected = selection(w, &from, &to);
    if (area) line_of(w, w->cursor, &start);
    int to_go = -1;                             /* where the cursor moves, if it only does that */
    bool up_down = false;
    switch (key) {
    case KEY_LEFT:
        to_go = selected && !shift ? from : ctrl ? word_from(w, w->cursor, -1)
              : (int)utf8_before(text, (size_t)w->cursor);
        break;
    case KEY_RIGHT:
        to_go = selected && !shift ? to : ctrl ? word_from(w, w->cursor, 1)
              : w->cursor < n ? (int)utf8_after(text, (size_t)w->cursor) : n;
        break;
    case KEY_HOME: to_go = ctrl ? 0 : start; break;
    case KEY_END:  to_go = ctrl || !area ? n : end_of(w, start); break;
    case KEY_UP: case KEY_DOWN: case KEY_PAGE_UP: case KEY_PAGE_DOWN:
        if (!area) return false;
        up_down = true;
        to_go = lines_from(w, key == KEY_UP ? -1 : key == KEY_DOWN ? 1
                              : key == KEY_PAGE_UP ? -rows_shown(w) : rows_shown(w));
        break;
    }
    if (to_go >= 0) {
        if (!up_down) w->want_x = -1;
        put_cursor(w, to_go, shift);
        show_cursor(w);
        return true;
    }
    if (key == CTRL_KEY('A')) {
        w->anchor = 0;
        w->cursor = n;
        return true;
    }
    if (key == CTRL_KEY('C')) {
        copy(ui, w);
        return true;
    }
    if (!ui_text_can_edit(w)) return false;
    char bytes[4];
    if (key == CTRL_KEY('V')) {
        clipboard_ask(ui->window);              /* EVENT_PASTE comes back */
        return true;
    } else if (key == CTRL_KEY('Z') || key == CTRL_KEY('Y')) {
        return take_back(w, key == CTRL_KEY('Y') || shift);
    } else if (key == CTRL_KEY('X')) {
        copy(ui, w);
        if (selected && !w->secret) replace(w, from, to, "", 0, NOTED);
    } else if (key == '\b' || key == KEY_DELETE) {
        if (!selected && key == '\b') from = (int)utf8_before(text, (size_t)w->cursor);
        if (!selected && key == KEY_DELETE && w->cursor < n) to = (int)utf8_after(text, (size_t)w->cursor);
        replace(w, from, to, "", 0, TYPED);
    } else if (key == '\n' && area) {
        replace(w, from, to, "\n", 1, TYPED);
    } else if ((key >= ' ' && key < 0x7F) || key >= 0xA0) {
        replace(w, from, to, bytes, (size_t)utf8_put(bytes, key), TYPED);
    } else {
        return false;
    }
    w->want_x = -1;
    show_cursor(w);
    return true;
}
