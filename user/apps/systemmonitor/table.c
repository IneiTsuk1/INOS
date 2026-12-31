/* See table.h. */
#include "table.h"
#include "canvas.h"
#include "font.h"
#include "icon.h"
#include "theme.h"

#define BAR_W  12                           /* kept free for the scroll bar */
#define PAD    10                           /* in a cell */
#define INDENT 20

struct table_row *table_add(struct table *t) {
    struct table_row *r = &t->rows[t->count < TABLE_ROWS ? t->count++ : TABLE_ROWS - 1];
    *r = (struct table_row){ .key = TABLE_NONE, .name = "" };
    return r;
}

/* Where names begin: after a row's arrow. */
static int first_x(const struct table *t) {
    return t->flat ? PAD : 34;
}

static int chosen_row(const struct table *t) {
    for (int i = 0; i < t->count && t->chosen != TABLE_NONE; i++) if (t->rows[i].key == t->chosen) return i;
    return -1;
}

const struct table_row *table_chosen(const struct table *t) {
    int i = chosen_row(t);
    return i < 0 ? NULL : &t->rows[i];
}

#define LEAST_FIRST 120

/* How many columns there is room for: the last ones go first. */
static int columns_shown(const struct table *t, int width) {
    int count = t->column_count, others = 0;
    for (int n = 1; n < count; n++) others += t->columns[n].width;
    while (count > 1 && width - BAR_W - others < LEAST_FIRST) others -= t->columns[--count].width;
    return count;
}

/* Column `i`, one of those: its left edge, and how wide it is, in a table of `width` pixels. */
static int column_at(const struct table *t, int i, int width, int *x) {
    int others = 0, left = 0, shown = columns_shown(t, width);
    for (int n = 1; n < shown; n++) others += t->columns[n].width;
    int first = width - BAR_W - others;
    for (int n = 1; n <= i; n++) left += n == 1 ? first : t->columns[n - 1].width;
    *x = left;
    return i == 0 ? first : t->columns[i].width;
}

int table_column_at(const struct ui_widget *heads, const struct table *t, int x) {
    for (int i = 0, left; i < columns_shown(t, heads->w); i++) {
        int wide = column_at(t, i, heads->w, &left);
        if (x >= left && x < left + wide) return i;
    }
    return -1;
}

/* ---- Drawing ------------------------------------------------------------------------------- */

/* A small arrow, `way`: 0 to the right, 1 down, 2 up. */
static void arrow(struct canvas *c, int x, int y, int way, uint32_t colour) {
    for (int i = 0; i < 2; i++) {
        if (way == 0) {
            canvas_line(c, x - 2 + i, y - 4, x + 2 + i, y, colour);
            canvas_line(c, x + 2 + i, y, x - 2 + i, y + 4, colour);
        } else {
            int tip = way == 1 ? 2 : -2;
            canvas_line(c, x - 4, y - tip + i, x, y + tip + i, colour);
            canvas_line(c, x, y + tip + i, x + 4, y - tip + i, colour);
        }
    }
}

static void write_cell(struct canvas *c, int x, int y, int w, int h, const char *text, bool right, uint32_t colour, int size) {
    int room = w - 2 * PAD, wide = font_width(text, size);
    if (wide > room) wide = room;
    font_draw_in(c, right ? x + w - PAD - wide : x + PAD, y + (h - font_height(size)) / 2, room, text, colour, size);
}

void table_draw_heads(struct canvas *c, const struct table *t) {
    const struct theme *th = theme();
    canvas_fill(c, 0, 0, c->width, c->height, th->card);
    for (int i = 0, x; i < columns_shown(t, c->width); i++) {
        const struct table_column *k = &t->columns[i];
        int wide = column_at(t, i, c->width, &x), low = c->height - 25;
        if (k->total[0]) write_cell(c, x, low - 21, wide, 24, k->total, k->number, th->ink, th->text_size + 4);
        write_cell(c, i == 0 ? x + first_x(t) - PAD : x, low, i == 0 ? wide - first_x(t) + PAD : wide, 22, k->title, k->number, th->dim, th->text_size);
        if (i > 0) canvas_fill_alpha(c, x, 2, 1, c->height - 2, th->edge, 90);
        if (i == t->sorted) {               /* beside the total if there is one, else beside the title */
            int beside = font_width(k->title, th->text_size);
            int at = k->total[0] ? x + PAD + 4 : k->number ? x + wide - PAD - beside - 9 : (i ? x + PAD : first_x(t)) + beside + 11;
            arrow(c, at, k->total[0] ? low - 9 : low + 11, t->down ? 1 : 2, th->dim);
        }
    }
    canvas_fill_alpha(c, 0, c->height - 1, c->width, 1, th->edge, 130);
}

static void draw_row(struct canvas *c, const struct table *t, const struct table_row *r, int y, bool focused) {
    const struct theme *th = theme();
    bool chosen = r->key == t->chosen;
    int size = th->text_size, x, room = c->width - BAR_W, shown = columns_shown(t, c->width);
    if (r->group) {
        if (chosen && focused) canvas_round(c, 1, y + 2, room - 2, TABLE_ROW_H - 4, 5, th->pressed, 150);
        arrow(c, 12, y + TABLE_ROW_H / 2, r->open, th->dim);
        write_cell(c, first_x(t) - 2 * PAD + 2, y, room - first_x(t), TABLE_ROW_H, r->name, false, th->ink, size + 2);
        return;
    }
    for (int i = 1; i < shown; i++) {
        int wide = column_at(t, i, c->width, &x);
        if (!t->columns[i].heat) continue;
        float heat = r->heat[i - 1] < 0 ? 0 : r->heat[i - 1] > 1 ? 1 : r->heat[i - 1];
        canvas_fill_alpha(c, x, y, wide, TABLE_ROW_H, th->accent, 22 + (int)(heat * 168));
        canvas_fill_alpha(c, x, y, 1, TABLE_ROW_H, th->card, 200);
    }
    if (chosen) {
        canvas_round(c, 1, y + 1, room - 2, TABLE_ROW_H - 2, 5, th->pressed, 150);
        canvas_round(c, 2, y + 7, 3, TABLE_ROW_H - 14, 2, focused ? th->accent : th->edge, 255);
    }
    int left = first_x(t) + r->depth * INDENT, first = column_at(t, 0, c->width, &x);
    if (r->opens) arrow(c, left - 14, y + TABLE_ROW_H / 2, r->open, th->dim);
    if (r->icon) {
        icon_draw(c, left, y + (TABLE_ROW_H - 16) / 2, 16, r->icon);
        left += 16;
    } else {
        left -= PAD;
    }
    write_cell(c, left, y, first - left, TABLE_ROW_H, r->name, false, th->ink, size);
    for (int i = 1; i < shown; i++) {
        int wide = column_at(t, i, c->width, &x);
        write_cell(c, x, y, wide, TABLE_ROW_H, r->cell[i - 1], t->columns[i].number, t->columns[i].heat ? th->ink : th->dim, size);
    }
}

void table_draw_rows(struct canvas *c, const struct ui_widget *w, const struct table *t, bool focused) {
    const struct theme *th = theme();
    canvas_fill(c, 0, 0, c->width, c->height, th->card);
    for (int i = w->top / TABLE_ROW_H; i < t->count && i * TABLE_ROW_H < w->top + c->height; i++) {
        draw_row(c, t, &t->rows[i], i * TABLE_ROW_H - w->top, focused);
    }
    if (t->count == 0 && t->empty) {
        int wide = font_width(t->empty, th->text_size);
        font_draw_in(c, wide < c->width ? (c->width - wide) / 2 : 0, 40, c->width, t->empty, th->dim, th->text_size);
    }
}

/* ---- Moving about --------------------------------------------------------------------------- */

void table_scroll(struct ui_widget *w, int pixels) {
    int last = w->max > w->h ? w->max - w->h : 0;
    w->top += pixels;
    if (w->top > last) w->top = last;
    if (w->top < 0) w->top = 0;
}

void table_fit(struct ui_widget *w, const struct table *t) {
    w->max = t->count * TABLE_ROW_H;
    table_scroll(w, 0);
}

int table_row_at(const struct ui_widget *w, const struct table *t, int y) {
    int i = y < 0 ? -1 : (y + w->top) / TABLE_ROW_H;
    return i < t->count ? i : -1;
}

void table_choose(struct ui_widget *w, struct table *t, int row) {
    t->chosen = row >= 0 && row < t->count ? t->rows[row].key : TABLE_NONE;
    if (t->chosen == TABLE_NONE) return;
    int y = row * TABLE_ROW_H;
    if (y < w->top) w->top = y;
    if (y + TABLE_ROW_H > w->top + w->h) w->top = y + TABLE_ROW_H - w->h;
    table_scroll(w, 0);
}

bool table_key(struct ui_widget *w, struct table *t, int key, int modifiers) {
    int at = chosen_row(t), to = at, page = w->h / TABLE_ROW_H > 1 ? w->h / TABLE_ROW_H - 1 : 1;
    if (t->count == 0 || (modifiers & (INPUT_CTRL | INPUT_ALT))) return false;
    if (key == KEY_UP) to = at < 0 ? 0 : at - 1;
    else if (key == KEY_DOWN) to = at + 1;
    else if (key == KEY_PAGE_UP) to = at - page;
    else if (key == KEY_PAGE_DOWN) to = at + page;
    else if (key == KEY_HOME) to = 0;
    else if (key == KEY_END) to = t->count - 1;
    else return false;
    if (to < 0) to = 0;
    if (to >= t->count) to = t->count - 1;
    table_choose(w, t, to);
    return true;
}
