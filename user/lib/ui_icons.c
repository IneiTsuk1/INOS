/* UI_ICONS: items with a name and an icon, in a grid, as rows, or as the
   places at the side of a window: see ui.h. */
#include "ui_internal.h"
#include "icon.h"

#define CELL_W  104                 /* a grid's cell, at least this wide */
#define CELL_H  92
#define BIG     48
#define ROW_H   26
#define SIDE_H  30
#define SMALL   16
#define INSET   4                   /* between the box and what is in it */
#define NOTE_W  210                 /* rows: the room at the right for the notes */
#define TINT    72                  /* of 255: how much of the accent, where it is only a tint */
#define CTRL_A  1

static int columns(const struct ui_widget *w) {
    int n = (w->w - 2 * INSET - UI_BAR_W) / CELL_W;
    return w->view != UI_VIEW_GRID || n < 1 ? 1 : n;
}

static int row_height(const struct ui_widget *w) {
    return w->view == UI_VIEW_GRID ? CELL_H : w->view == UI_VIEW_ROWS ? ROW_H : SIDE_H;
}

/* How wide one is: together they fill the box. */
static int cell_width(const struct ui_widget *w) {
    int bar = ui_icons_rows(w) > ui_icons_rows_shown(w) || w->view == UI_VIEW_GRID ? UI_BAR_W : 0;
    return (w->w - 2 * INSET - bar) / columns(w);
}

int ui_icons_rows(const struct ui_widget *w) {
    return (w->count + columns(w) - 1) / columns(w);
}

int ui_icons_rows_shown(const struct ui_widget *w) {
    int n = (w->h - 2 * INSET) / row_height(w);
    return n > 0 ? n : 1;
}

int ui_icons_at(const struct ui_widget *w, int x, int y) {
    int across = columns(w), wide = cell_width(w);
    x -= w->x + INSET;
    y -= w->y + INSET;
    if (x < 0 || y < 0 || x >= across * wide || y >= ui_icons_rows_shown(w) * row_height(w)) return -1;
    int item = (w->top + y / row_height(w)) * across + x / wide;
    return item < w->count ? item : -1;
}

/* ---- Drawing ------------------------------------------------------------------------ */

/* The notes' part of a row this wide. */
static int notes_room(const struct ui_widget *w, int wide) {
    if (w->notes == NULL || w->view != UI_VIEW_ROWS) return 0;
    return w->notes_w ? w->notes_w : wide > 2 * NOTE_W ? NOTE_W : 0;
}

int ui_icons_notes_x(const struct ui_widget *w) {
    int wide = cell_width(w);
    return w->x + INSET + wide - notes_room(w, wide);
}

bool ui_icons_name(const struct ui_widget *w, int item, int *x, int *y, int *width, int *height, int *text) {
    int across = columns(w), wide = cell_width(w), high = row_height(w), row = item / across - w->top;
    if (item < 0 || item >= w->count || row < 0 || row >= ui_icons_rows_shown(w)) return false;
    *text = font_width(w->items[item], theme()->text_size);
    *x = w->x + INSET + item % across * wide;
    *y = w->y + INSET + row * high;
    if (w->view == UI_VIEW_GRID) {
        *x += 6;
        *y += 10 + BIG + 4;
        *width = wide - 12;
        *height = 22;
        return true;
    }
    int left = (w->view == UI_VIEW_SIDE ? 12 : 8) + SMALL + 9;
    *x += left;
    *width = wide - left - 8 - notes_room(w, wide);
    *height = high;
    return true;
}

static bool is_chosen(const struct ui_widget *w, int i) {
    return w->marks ? w->marks[i] : i == w->selected;
}

static void write_text(struct canvas *c, int x, int y, int most, int h, const char *text, uint32_t colour) {
    int size = theme()->text_size;
    font_draw_in(c, x, y + (h - font_height(size)) / 2, most, text, colour, size);
}

/* The columns of a note, with a '\t' between them. */
static void write_notes(struct canvas *c, int x, int y, int room, int h, const char *note, uint32_t colour) {
    int count = 1;
    for (const char *p = note; (p = strchr(p, '\t')) != NULL; p++) count++;
    for (int i = 0; i < count; i++) {
        char text[64];
        size_t n = strcspn(note, "\t");
        snprintf(text, sizeof(text), "%.*s", (int)n, note);
        write_text(c, x + i * room / count, y, room / count - 8, h, text, colour);
        note += n + (note[n] == '\t');
    }
}

static void draw_item(struct canvas *c, const struct ui_widget *w, int i, int x, int y, int wide, bool focused) {
    const struct theme *th = theme();
    bool chosen = is_chosen(w, i), target = w->drop_at == i + 1;
    bool strong = (chosen && focused && w->view != UI_VIEW_SIDE && !w->bare) || target;
    uint32_t ink = strong ? th->accent_ink : w->disabled ? th->dim : th->ink;
    int high = row_height(w);
    if (chosen || target) {
        int gap = w->view == UI_VIEW_ROWS ? 0 : 2;
        canvas_round(c, x + gap, y + gap / 2, wide - 2 * gap, high - gap, w->view == UI_VIEW_ROWS ? 5 : 8,
                     strong || (w->bare && focused) ? th->accent : th->pressed, w->bare && focused && !strong ? TINT : 255);
    }
    if (w->view == UI_VIEW_GRID) {
        int room = wide - 12, text = font_width(w->items[i], th->text_size);
        if (text > room) text = room;
        icon_draw(c, x + (wide - BIG) / 2, y + 10, BIG, w->icons[i]);
        write_text(c, x + (wide - text) / 2, y + 10 + BIG + 4, text + 1, 22, w->items[i], ink);
        return;
    }
    int left = w->view == UI_VIEW_SIDE ? 12 : 8, note = notes_room(w, wide);
    icon_draw(c, x + left, y + (high - SMALL) / 2, SMALL, w->icons[i]);
    write_text(c, x + left + SMALL + 9, y, wide - left - SMALL - 17 - note, high, w->items[i], ink);
    if (note) write_notes(c, x + wide - note, y, note, high, w->notes[i], strong ? th->accent_ink : th->dim);
}

void ui_icons_draw(struct canvas *c, const struct ui_widget *w, bool focused) {
    const struct theme *th = theme();
    if (w->view != UI_VIEW_SIDE && !w->bare) {
        canvas_round(c, w->x, w->y, w->w, w->h, 8, th->button, 255);
        canvas_round(c, w->x + 1, w->y + 1, w->w - 2, w->h - 2, 7, th->field, 255);
    }
    struct canvas in = canvas_part(c, w->x + INSET, w->y + INSET, w->w - 2 * INSET, w->h - 2 * INSET);
    int across = columns(w), wide = cell_width(w), high = row_height(w), rows = ui_icons_rows_shown(w);
    for (int i = w->top * across; i < w->count && i < (w->top + rows) * across; i++) {
        draw_item(&in, w, i, i % across * wide, (i / across - w->top) * high, wide, focused);
    }
}

/* ---- Choosing ------------------------------------------------------------------------- */

static void show_item(struct ui_widget *w) {
    int row = w->selected / columns(w), shown = ui_icons_rows_shown(w), last = ui_icons_rows(w) - shown;
    if (w->selected >= 0 && row < w->top) w->top = row;
    if (w->selected >= 0 && row >= w->top + shown) w->top = row - shown + 1;
    if (w->top > last) w->top = last;
    if (w->top < 0) w->top = 0;
}

static void mark_only(struct ui_widget *w, int from, int to) {
    if (from > to) {
        int other = from;
        from = to;
        to = other;
    }
    for (int i = 0; w->marks && i < w->count; i++) w->marks[i] = i >= from && i <= to && from >= 0;
}

void ui_choose(struct ui_widget *w, int item) {
    if (item >= w->count) item = w->count - 1;
    w->selected = item;
    if (w->kind == UI_CHOICE || w->kind == UI_TABS) return;     /* they do not scroll */
    if (w->kind != UI_ICONS) {
        int shown = (w->h - 4) / UI_LINE_H;
        if (item >= 0 && item < w->top) w->top = item;
        if (shown > 0 && item >= w->top + shown) w->top = item - shown + 1;
        return;
    }
    w->anchor = item;
    mark_only(w, item, item);
    show_item(w);
}

void ui_icons_set(struct ui_widget *w, const char *const *items, const char *const *icons,
                  const char *const *notes, bool *marks, int count) {
    w->items = items;
    w->icons = icons;
    w->notes = notes;
    w->marks = marks;
    w->count = count;
    w->top = 0;
    w->selected = w->anchor = -1;
}

bool ui_icons_press(struct ui_widget *w, int item, int modifiers) {
    if (item >= 0 && w->marks && (modifiers & INPUT_CTRL)) {
        w->marks[item] = !w->marks[item];
        w->selected = w->anchor = item;
    } else if (item >= 0 && w->marks && (modifiers & INPUT_SHIFT) && w->anchor >= 0) {
        w->selected = item;
        mark_only(w, w->anchor, item);
    } else if (item >= 0 && w->marks && w->marks[item]) {
        w->selected = w->anchor = item;
        return false;
    } else if (item >= 0 || w->view != UI_VIEW_SIDE) {      /* a window is always somewhere */
        ui_choose(w, item);
    }
    return true;
}

/* The next item that starts with this letter. */
static bool find_letter(struct ui_widget *w, int key) {
    for (int step = 1; step <= w->count; step++) {
        int i = ((w->selected < 0 ? -1 : w->selected) + step) % w->count;
        if (tolower((unsigned char)w->items[i][0]) != tolower(key)) continue;
        ui_choose(w, i);
        return true;
    }
    return false;
}

bool ui_icons_key(struct ui_widget *w, int key, int modifiers) {
    int across = columns(w), page = ui_icons_rows_shown(w) * across, to = w->selected;
    if (w->count == 0 || (modifiers & INPUT_ALT)) return false;
    if (key == CTRL_A && w->marks) {
        mark_only(w, 0, w->count - 1);
        if (w->selected < 0) w->selected = w->anchor = 0;
        return true;
    }
    if (key == KEY_LEFT && w->view == UI_VIEW_GRID) to--;
    else if (key == KEY_RIGHT && w->view == UI_VIEW_GRID) to++;
    else if (key == KEY_UP) to -= across;
    else if (key == KEY_DOWN) to += across;
    else if (key == KEY_PAGE_UP) to -= page;
    else if (key == KEY_PAGE_DOWN) to += page;
    else if (key == KEY_HOME) to = 0;
    else if (key == KEY_END) to = w->count - 1;
    else if (key > ' ' && key < 0x7F && !(modifiers & (INPUT_CTRL | INPUT_ALT))) return find_letter(w, key);
    else return false;
    if (w->selected < 0 || (to < 0 && w->selected < across)) to = w->selected < 0 ? 0 : w->selected;
    if (to < 0) to = 0;
    if (to >= w->count) to = w->count - 1;
    if ((modifiers & INPUT_SHIFT) && w->marks && w->anchor >= 0) {
        w->selected = to;
        mark_only(w, w->anchor, to);
        show_item(w);
    } else {
        ui_choose(w, to);
    }
    return true;
}
