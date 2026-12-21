/* edit FILE: a small full-screen text editor, with keys like nano's. */
#include <stdint.h>
#include "shell.h"
#include "console.h"
#include "keyboard.h"
#include "print.h"
#include "string.h"
#include "heap.h"
#include "vfs.h"
#include "path.h"

/* ---- The text: an array of lines ------------------------------------------ */

struct line {
    char *text;                     /* from kmalloc; no '\n', no '\0' */
    size_t length, capacity;
};

static struct line *lines;          /* the document                     */
static size_t line_count, line_capacity;
static struct line clipboard;       /* the last line cut with Ctrl+K     */
static bool have_clipboard;

/* Make room in `l` for at least `needed` characters. */
static bool line_reserve(struct line *l, size_t needed) {
    if (needed <= l->capacity) return true;
    size_t capacity = l->capacity ? l->capacity : 16;
    while (capacity < needed) capacity *= 2;
    char *bigger = kmalloc(capacity);
    if (bigger == NULL) return false;
    if (l->length) memcpy(bigger, l->text, l->length);
    kfree(l->text);
    l->text = bigger;
    l->capacity = capacity;
    return true;
}

/* Put a new line, holding `text`, at position `at` in the document. */
static bool insert_line(size_t at, const char *text, size_t length) {
    if (line_count == line_capacity) {
        size_t capacity = line_capacity ? line_capacity * 2 : 64;
        struct line *bigger = kmalloc(capacity * sizeof(struct line));
        if (bigger == NULL) return false;
        if (line_count) memcpy(bigger, lines, line_count * sizeof(struct line));
        kfree(lines);
        lines = bigger;
        line_capacity = capacity;
    }
    struct line l = { NULL, 0, 0 };
    if (!line_reserve(&l, length)) return false;
    if (length) memcpy(l.text, text, length);
    l.length = length;
    memmove(&lines[at + 1], &lines[at], (line_count - at) * sizeof(struct line));
    lines[at] = l;
    line_count++;
    return true;
}

static void delete_line(size_t at) {
    kfree(lines[at].text);
    memmove(&lines[at], &lines[at + 1], (line_count - at - 1) * sizeof(struct line));
    line_count--;
}

static void free_document(void) {
    for (size_t i = 0; i < line_count; i++) kfree(lines[i].text);
    kfree(lines);
    lines = NULL;
    line_count = line_capacity = 0;
}

/* Split a file's text into lines. A '\n' at the very end finishes the
   last line rather than starting an empty one. */
static bool load_text(const char *text, size_t size) {
    size_t start = 0;
    for (size_t i = 0; i <= size; i++) {
        if (i == size && start == size && line_count > 0) break;
        if (i == size || text[i] == '\n') {
            if (!insert_line(line_count, text + start, i - start)) return false;
            start = i + 1;
        }
    }
    return true;
}

/* ---- The screen ---------------------------------------------------------- */

static const char *file_name;       /* as the user typed it    */
static size_t columns, rows;        /* the screen's size       */
static size_t text_rows;            /* rows 1 .. rows-3 show text */
static size_t row, col;             /* the cursor, in the text */
static size_t top, left;            /* the first line and column shown */
static bool modified;
static bool saved_once;               /* saved at least once since edit started */
static char message[128];           /* shown on the row above the help */

/* What is on the screen now, so only cells that change are drawn again:
   drawing a character means setting 256 pixels one by one. */
static char *shown;                 /* columns * rows characters */
static bool *shown_inverted;

static void draw_cell(size_t x, size_t y, char c, bool inverted) {
    size_t i = y * columns + x;
    if (shown[i] == c && shown_inverted[i] == inverted) return;
    shown[i] = c;
    shown_inverted[i] = inverted;
    console_draw_at(x, y, c, inverted);
}

/* Write `text` on row `y`, padded with spaces to the full width. */
static void draw_row(size_t y, const char *text, bool inverted) {
    size_t x = 0;
    for (; x < columns && text[x]; x++) draw_cell(x, y, text[x], inverted);
    for (; x < columns; x++) draw_cell(x, y, ' ', inverted);
}

static void set_message(const char *text) {
    size_t n = strlen(text);
    if (n >= sizeof(message)) n = sizeof(message) - 1;
    memcpy(message, text, n);
    message[n] = '\0';
}

/* Join up to three strings into `out` (a small kprintf for this file). */
static void join(char *out, size_t size, const char *a, const char *b, const char *c) {
    size_t used = 0;
    const char *parts[3] = { a, b, c };
    for (int i = 0; i < 3; i++) {
        for (const char *p = parts[i]; p && *p && used + 1 < size; p++) out[used++] = *p;
    }
    out[used] = '\0';
}

/* Scroll so the cursor is on the screen. */
static void keep_cursor_visible(void) {
    if (row < top) top = row;
    if (row >= top + text_rows) top = row - text_rows + 1;
    if (col < left) left = col;
    if (col >= left + columns) left = col - columns + 1;
}

static void number_text(size_t value, char *out) {
    char digits[20];
    int count = 0;
    do digits[count++] = '0' + value % 10; while ((value /= 10) > 0);
    int i = 0;
    while (count > 0) out[i++] = digits[--count];
    out[i] = '\0';
}

static void redraw(void) {
    keep_cursor_visible();
    char bar[160], line_number[24], total[24];
    number_text(row + 1, line_number);
    number_text(line_count, total);
    join(bar, sizeof(bar), "  edit: ", file_name, modified ? "  (modified)" : "");
    size_t n = strlen(bar);                      /* "line 3/20" on the right */
    char where[64];
    join(where, sizeof(where), "line ", line_number, "/");
    join(where, sizeof(where), where, total, "  ");
    size_t w = strlen(where);
    while (n + w < columns && n + 1 < sizeof(bar)) bar[n++] = ' ';
    bar[n] = '\0';
    join(bar, sizeof(bar), bar, where, NULL);
    draw_row(0, bar, true);

    for (size_t y = 0; y < text_rows; y++) {
        size_t index = top + y;
        for (size_t x = 0; x < columns; x++) {
            char c = ' ';
            if (index < line_count && left + x < lines[index].length) c = lines[index].text[left + x];
            draw_cell(x, y + 1, c, false);
        }
    }
    draw_row(rows - 2, message, false);
    draw_row(rows - 1, " ^S Save  ^X Exit  ^K Cut line  ^U Paste  ^W Find  PgUp/PgDn", true);
    console_move_cursor(col - left, row - top + 1);
}

/* Ask a question on the message row; read keys until Enter or Esc.
   Returns false for Esc or Ctrl+C. */
static bool ask(const char *question, char *answer, size_t size) {
    size_t length = 0;
    answer[0] = '\0';
    for (;;) {
        char text[160];
        join(text, sizeof(text), question, answer, NULL);
        draw_row(rows - 2, text, false);
        console_move_cursor(strlen(text) < columns ? strlen(text) : columns - 1, rows - 2);
        int key = keyboard_getchar();
        if (key == '\n') return true;
        if (key == 27 || key == CTRL('c')) return false;
        if (key == '\b' && length > 0) answer[--length] = '\0';
        if (key >= ' ' && key <= '~' && length + 1 < size) {
            answer[length++] = key;
            answer[length] = '\0';
        }
    }
}

/* ---- Saving ---------------------------------------------------------------- */

static bool save(void) {
    size_t total = 0;
    for (size_t i = 0; i < line_count; i++) total += lines[i].length + 1;
    /* One empty line is an empty file; otherwise every line ends in '\n'. */
    if (line_count == 1 && lines[0].length == 0) total = 0;
    char *data = kmalloc(total + 1);
    if (data == NULL) {
        set_message("Out of memory: not saved");
        return false;
    }
    size_t used = 0;
    for (size_t i = 0; i < line_count && total > 0; i++) {
        memcpy(data + used, lines[i].text, lines[i].length);
        used += lines[i].length;
        data[used++] = '\n';
    }
    bool ok = shell_write_file(file_name, data, used, false);
    kfree(data);
    if (!ok) {
        set_message("Could not save (read-only disk?)");
        return false;
    }
    modified = false;
    saved_once = true;
    char lines_text[24];
    number_text(line_count, lines_text);
    char text[96];
    join(text, sizeof(text), "Saved ", lines_text, " lines");
    set_message(text);
    return true;
}

/* ---- Editing ----------------------------------------------------------------- */

static void insert_char(char c) {
    struct line *l = &lines[row];
    if (!line_reserve(l, l->length + 1)) return;
    memmove(l->text + col + 1, l->text + col, l->length - col);
    l->text[col++] = c;
    l->length++;
    modified = true;
}

/* Enter: the rest of the line moves down to a new line. */
static void split_line(void) {
    struct line *l = &lines[row];
    if (!insert_line(row + 1, l->text + col, l->length - col)) return;
    lines[row].length = col;                     /* insert_line may move `lines` */
    row++;
    col = 0;
    modified = true;
}

/* Backspace at the start of a line: join it onto the line above. */
static void join_with_previous(void) {
    struct line *above = &lines[row - 1], *l = &lines[row];
    if (!line_reserve(above, above->length + l->length)) return;
    size_t at = above->length;
    memcpy(above->text + at, l->text, l->length);
    above->length += l->length;
    delete_line(row);
    row--;
    col = at;
    modified = true;
}

static void backspace(void) {
    if (col > 0) {
        struct line *l = &lines[row];
        memmove(l->text + col - 1, l->text + col, l->length - col);
        l->length--;
        col--;
        modified = true;
    } else if (row > 0) {
        join_with_previous();
    }
}

static void delete_forward(void) {
    if (col < lines[row].length) {
        col++;
        backspace();
    } else if (row + 1 < line_count) {
        row++;
        col = 0;
        join_with_previous();
    }
}

/* Ctrl+K: cut the whole line into the clipboard. */
static void cut_line(void) {
    kfree(clipboard.text);
    clipboard = (struct line){ NULL, 0, 0 };
    if (line_reserve(&clipboard, lines[row].length) && lines[row].length) {
        memcpy(clipboard.text, lines[row].text, lines[row].length);
    }
    clipboard.length = lines[row].length;
    have_clipboard = true;
    if (line_count > 1) {
        delete_line(row);
        if (row == line_count) row--;
    } else {
        lines[0].length = 0;                     /* always keep one line */
    }
    col = 0;
    modified = true;
}

/* Ctrl+U: paste the cut line above the cursor's line. */
static void paste_line(void) {
    if (!have_clipboard) return;
    if (insert_line(row, clipboard.text, clipboard.length)) {
        row++;
        modified = true;
    }
}

/* Ctrl+W: find text, starting after the cursor and wrapping around. */
static void find(void) {
    static char query[64];
    char answer[64];
    if (!ask("Find: ", answer, sizeof(answer))) {
        set_message("");
        return;
    }
    if (answer[0]) memcpy(query, answer, sizeof(query));   /* empty: search again */
    size_t n = strlen(query);
    if (n == 0) return;
    for (size_t step = 0; step <= line_count; step++) {
        size_t index = (row + step) % line_count;
        size_t start = step == 0 ? col + 1 : 0;
        struct line *l = &lines[index];
        for (size_t at = start; at + n <= l->length; at++) {
            if (strncmp(l->text + at, query, n) == 0) {
                row = index;
                col = at;
                set_message("");
                return;
            }
        }
    }
    set_message("Not found");
}

/* Keep the cursor inside the line after moving up or down. */
static void clamp_column(void) {
    if (col > lines[row].length) col = lines[row].length;
}

/* ---- The command ------------------------------------------------------------- */

static void cmd_edit(int argc, char **argv) {
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    if (print_capturing()) {
        shell_error("edit: needs the screen, so it cannot be used with | or >\n");
        return;
    }
    char path[PATH_MAX];
    struct vfs_node file;
    if (!shell_path(argv[1], path)) return;
    bool exists = vfs_find(path, &file);
    if (exists && file.is_directory) {
        shell_error("edit: %s is a directory\n", argv[1]);
        return;
    }
    char *text = exists ? (char *)vfs_read_file(&file) : NULL;
    if (exists && text == NULL) {
        shell_error("edit: could not read %s\n", argv[1]);
        return;
    }
    bool ok = load_text(text ? text : "", exists ? file.size : 0);
    kfree(text);
    columns = console_columns();
    rows = console_rows();
    shown = kmalloc(columns * rows);
    shown_inverted = kmalloc(columns * rows);
    if (!ok || shown == NULL || shown_inverted == NULL) {
        free_document();
        kfree(shown);
        kfree(shown_inverted);
        shell_error("edit: out of memory\n");
        return;
    }
    memset(shown, 0, columns * rows);            /* 0: nothing is known yet */
    memset(shown_inverted, 0, columns * rows);
    file_name = argv[1];
    text_rows = rows - 3;
    row = col = top = left = 0;
    modified = saved_once = false;
    set_message(exists ? "" : "New file");

    console_clear();
    console_show_cursor(true);
    for (;;) {
        redraw();
        int key = keyboard_getchar();
        if (key != CTRL('x')) set_message("");
        if (key >= ' ' && key <= '~') insert_char(key);
        else if (key == '\t') for (int i = 0; i < 4; i++) insert_char(' ');
        else if (key == '\n') split_line();
        else if (key == '\b') backspace();
        else if (key == KEY_DELETE) delete_forward();
        else if (key == KEY_LEFT) {
            if (col > 0) col--;
            else if (row > 0) col = lines[--row].length;     /* to the end of the line above */
        } else if (key == KEY_RIGHT) {
            if (col < lines[row].length) col++;
            else if (row + 1 < line_count) { row++; col = 0; }
        } else if (key == KEY_UP) {
            if (row > 0) row--;
            clamp_column();
        } else if (key == KEY_DOWN) {
            if (row + 1 < line_count) row++;
            clamp_column();
        } else if (key == KEY_HOME || key == CTRL('a')) col = 0;
        else if (key == KEY_END || key == CTRL('e')) col = lines[row].length;
        else if (key == KEY_PAGE_UP) {
            row = row > text_rows ? row - text_rows : 0;
            clamp_column();
        } else if (key == KEY_PAGE_DOWN) {
            row = row + text_rows < line_count ? row + text_rows : line_count - 1;
            clamp_column();
        }
        else if (key == CTRL('k')) cut_line();
        else if (key == CTRL('u')) paste_line();
        else if (key == CTRL('w')) find();
        else if (key == CTRL('s') || key == CTRL('o')) save();
        else if (key == CTRL('x')) {
            if (modified) {
                char answer[4];
                if (!ask("Save changes? (y/n, Esc to keep editing) ", answer, sizeof(answer))) {
                    set_message("");
                    continue;
                }
                if ((answer[0] == 'y' || answer[0] == 'Y') && !save()) continue;
                if (answer[0] != 'y' && answer[0] != 'Y' && answer[0] != 'n' && answer[0] != 'N') {
                    set_message("Type y or n, then Enter");
                    continue;
                }
            }
            break;
        }
    }
    console_show_cursor(false);
    console_clear();
    if (modified) kprintf("edit: %s was not saved\n", argv[1]);
    else if (saved_once) kprintf("edit: saved %s (%lu %s)\n", argv[1], line_count,
                                 line_count == 1 ? "line" : "lines");
    free_document();
    kfree(shown);
    kfree(shown_inverted);
}

const struct command edit_commands[] = {
    { "edit", "edit FILE", "edit a text file on the whole screen (^S save, ^X exit)", NEEDS_FILES, cmd_edit },
    { NULL, NULL, NULL, NEEDS_FILES, NULL },
};
