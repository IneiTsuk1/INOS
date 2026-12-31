/* Menus: the menu bar, what drops down from it, menus that pop up at the
   pointer or under a button, and the ones beside their items: see ui.h. */
#include "ui_internal.h"
#include "icon.h"

#define MENU_W   160
#define ROOMY_W  268
#define ROOMY_H  30                 /* a line of a roomy menu, */
#define STRIP_H  50                 /* what stands beside each other at its top, */
#define GAP_H    9                  /* and the room for a line between items */
#define ROUND    5
#define SHADOW   (UI_MENU_SHADOW - 2)       /* it is 2 lower */

struct box { int x, y, w, h; };

static struct canvas canvas(struct ui *ui) {
    return (struct canvas){ ui->pixels, ui->width, ui->height, ui->width };
}

static void text_in(struct canvas *c, int x, int y, int width, int h, const char *s, uint32_t colour) {
    int size = theme()->text_size;
    font_draw_in(c, x, y + (h - font_height(size)) / 2, width, s, colour, size);
}

/* ---- Where things are ------------------------------------------------------------------------- */

static int bar_width(const struct ui *ui, int menu) {
    return font_width(ui->menus[menu].title, theme()->text_size) + 16;
}

static int bar_x(const struct ui *ui, int menu) {
    int x = 6;
    for (int i = 0; i < menu; i++) x += bar_width(ui, i);
    return x;
}

static int menu_width(const struct ui_menu *m) {
    return m->roomy ? ROOMY_W : MENU_W;
}

/* Item `i`, from the menu's own corner. i == count: only `y` means something, the
   end of the last one. */
static struct box item_box(const struct ui_menu *m, int i) {
    if (!m->roomy) return (struct box){ 2, 2 + i * UI_LINE_H, MENU_W - 4, UI_LINE_H };
    int pad = 5, y = pad, room = ROOMY_W - 2 * pad;
    if (i < m->strip) return (struct box){ pad + i * room / m->strip, y, room / m->strip, STRIP_H };
    if (m->strip > 0) y += STRIP_H + GAP_H;
    for (int n = m->strip; n < i; n++) y += ROOMY_H + (m->lines[n] ? GAP_H : 0);
    if (i < m->count && m->lines[i]) y += GAP_H;
    return (struct box){ pad, y, room, ROOMY_H };
}

static int menu_height(const struct ui_menu *m) {
    return item_box(m, m->count).y + (m->roomy ? 5 : 2);
}

void ui_menu_size(const struct ui_menu *menu, int *width, int *height) {
    *width = menu_width(menu);
    *height = menu_height(menu);
}

/* The menu that is open, or NULL, and where it is. */
static const struct ui_menu *open_one(const struct ui *ui, int *x, int *y) {
    if (ui->open_menu < 0 || ui->open_menu == UI_MENU_CHOICE) return NULL;
    bool popup = ui->open_menu == UI_MENU_POPUP;
    *x = popup ? ui->popup_x : bar_x(ui, ui->open_menu);
    *y = popup ? ui->popup_y : UI_MENU_BAR_H;
    return popup ? ui->popup : &ui->menus[ui->open_menu];
}

/* What is at (x, y) of the window, for a menu at (left, top): an item, or -1, and
   whether that is in the menu at all. */
static int item_at(const struct ui_menu *m, int left, int top, int x, int y, bool *in) {
    x -= left;
    y -= top;
    *in = x >= 0 && y >= 0 && x < menu_width(m) && y < menu_height(m);
    for (int i = 0; *in && i < m->count; i++) {
        struct box b = item_box(m, i);
        if (y >= b.y && y < b.y + b.h && (!m->roomy || (x >= b.x && x < b.x + b.w))) return i;
    }
    return -1;
}

/* ---- Drawing ---------------------------------------------------------------------------------- */

void ui_menu_draw_bar(struct ui *ui) {
    struct canvas p = canvas(ui);
    const struct theme *th = theme();
    if (ui->menu_count == 0) return;
    canvas_fill(&p, 0, UI_MENU_BAR_H - 1, ui->width, 1, th->button);
    for (int i = 0, x = 6; i < ui->menu_count; i++) {
        int w = bar_width(ui, i);
        if (i == ui->open_menu) canvas_round(&p, x, 0, w, UI_MENU_BAR_H - 1, ROUND, th->accent, 255);
        text_in(&p, x + 8, 0, w, UI_MENU_BAR_H - 1, ui->menus[i].title, i == ui->open_menu ? th->accent_ink : th->ink);
        x += w;
    }
}

static void draw_strip_item(struct canvas *p, const struct ui_menu *m, int i, struct box b, uint32_t ink) {
    int text = font_width(m->items[i], theme()->text_size);
    if (text > b.w - 4) text = b.w - 4;
    if (m->icons[i]) icon_draw(p, b.x + (b.w - 16) / 2, b.y + 8, 16, m->icons[i]);
    text_in(p, b.x + (b.w - text) / 2, b.y + 27, text + 1, 20, m->items[i], ink);
}

static void draw_roomy_item(struct canvas *p, const struct ui_menu *m, int i, struct box b, uint32_t ink) {
    const struct theme *th = theme();
    int right = b.x + b.w - 10, middle = b.y + b.h / 2;
    if (m->ticks[i]) {
        for (int n = 0; n < 2; n++) {
            canvas_line(p, b.x + 11, middle + n, b.x + 15, middle + 4 + n, th->ink);
            canvas_line(p, b.x + 15, middle + 4 + n, b.x + 23, middle - 4 + n, th->ink);
        }
    } else if (m->icons[i]) {
        icon_draw(p, b.x + 9, middle - 8, 16, m->icons[i]);
    }
    if (m->subs[i]) {
        for (int n = 0; n < 2; n++) {
            canvas_line(p, right - 5 + n, middle - 4, right - 1 + n, middle, th->dim);
            canvas_line(p, right - 1 + n, middle, right - 5 + n, middle + 4, th->dim);
        }
        right -= 12;
    } else if (m->keys[i]) {
        int wide = font_width(m->keys[i], th->text_size);
        text_in(p, right - wide, b.y, wide + 1, b.h, m->keys[i], th->dim);
        right -= wide + 8;
    }
    text_in(p, b.x + 36, b.y, right - b.x - 36, b.h, m->items[i], ink);
}

static void draw_menu(struct canvas *p, const struct ui_menu *m, int x, int y, int line) {
    const struct theme *th = theme();
    int w = menu_width(m), h = menu_height(m), round = m->roomy ? 8 : ROUND;
    for (int i = SHADOW; i > 0 && m->roomy; i--) canvas_round(p, x - i, y - i + 2, w + 2 * i, h + 2 * i, round + i, 0, 8);
    canvas_round(p, x, y, w, h, round, th->edge, 255);
    canvas_round(p, x + 1, y + 1, w - 2, h - 2, round - 1, th->field, 255);
    for (int i = 0; i < m->count; i++) {
        struct box b = item_box(m, i);
        bool here = i == line && !m->dim[i];
        uint32_t ink = m->dim[i] ? th->dim : here && !m->roomy ? th->accent_ink : th->ink;
        b.x += x;
        b.y += y;
        if (here) canvas_round(p, b.x, b.y, b.w, b.h, m->roomy ? ROUND : ROUND - 1, m->roomy ? th->pressed : th->accent, 255);
        if (!m->roomy) text_in(p, b.x + 6, b.y, b.w - 12, b.h, m->items[i], ink);
        else if (i < m->strip) draw_strip_item(p, m, i, b, ink);
        else draw_roomy_item(p, m, i, b, ink);
        if (m->dim[i] && m->icons[i]) canvas_fill_alpha(p, b.x, b.y, b.w, b.h, th->field, 150);
        if (m->roomy && ((m->lines[i] && i > m->strip) || (m->strip > 0 && i == m->strip))) {
            canvas_fill(p, x + 1, b.y - GAP_H / 2 - 1, w - 2, 1, th->button);
        }
    }
}

void ui_menu_draw(struct ui *ui) {
    struct canvas p = canvas(ui);
    int x, y;
    const struct ui_menu *m = open_one(ui, &x, &y);
    if (m == NULL) return;
    draw_menu(&p, m, x, y, ui->menu_line);
    if (ui->sub) draw_menu(&p, ui->sub, ui->sub_x, ui->sub_y, ui->sub_line);
}

/* ---- Opening and closing ---------------------------------------------------------------------- */

static int kept_in(int at, int size, int room) {
    if (at + size > room) at = room - size;
    return at < 0 ? 0 : at;
}

static void popup_at(struct ui *ui, const struct ui_menu *menu, int x, int y) {
    ui->popup = menu;
    ui->popup_x = kept_in(x, menu_width(menu), ui->width);
    ui->popup_y = kept_in(y, menu_height(menu), ui->height);
    ui_menu_close(ui);
    ui->open_menu = UI_MENU_POPUP;
    ui_draw(ui);
}

void ui_popup(struct ui *ui, const struct ui_menu *menu) {
    popup_at(ui, menu, ui->press_x, ui->press_y);
}

void ui_popup_under(struct ui *ui, const struct ui_menu *menu, const struct ui_widget *w) {
    popup_at(ui, menu, w->x, w->y + w->h + 2);
}

void ui_menu_close(struct ui *ui) {
    ui->open_menu = ui->menu_line = ui->sub_line = -1;
    ui->sub = NULL;
}

void ui_menu_close_sub(struct ui *ui) {
    ui->sub = NULL;
    ui->sub_line = -1;
    ui_draw(ui);
}

/* Item `line` is the chosen one of the open menu, and what it has beside it opens. */
static void go_to_item(struct ui *ui, int line) {
    int x, y;
    const struct ui_menu *m = open_one(ui, &x, &y);
    ui->menu_line = line;
    ui->sub = line >= 0 && !m->dim[line] ? m->subs[line] : NULL;
    ui->sub_line = -1;
    if (ui->sub == NULL) return;
    int w = menu_width(ui->sub), right = x + menu_width(m) - 3;
    ui->sub_x = right + w <= ui->width || x < w - 3 ? kept_in(right, w, ui->width) : x - w + 3;
    ui->sub_y = kept_in(y + item_box(m, line).y - 5, menu_height(ui->sub), ui->height);
}

static struct ui_action pick(struct ui *ui, const struct ui_menu *m, int line) {
    struct ui_action a = { .kind = UI_MENU, .id = m->ids[line] };
    ui_menu_close(ui);
    ui_draw(ui);
    return a;
}

/* ---- The mouse and the keys --------------------------------------------------------------------- */

/* The mouse, with a menu open or on the menu bar. */
struct ui_action ui_menu_mouse(struct ui *ui, int x, int y, bool pressed) {
    struct ui_action nothing = { .kind = UI_NOTHING };
    int mx, my, was = ui->menu_line, was_sub = ui->sub_line;
    const struct ui_menu *m = open_one(ui, &mx, &my);
    bool in_menu = false, in_sub = false;
    int sub_line = ui->sub ? item_at(ui->sub, ui->sub_x, ui->sub_y, x, y, &in_sub) : -1;
    int line = m && !in_sub ? item_at(m, mx, my, x, y, &in_menu) : -1;
    if (!pressed) {                                 /* the item under the pointer is lit */
        if (in_sub) ui->sub_line = sub_line;
        else if (in_menu && line >= 0 && (line != was || ui->sub == NULL)) go_to_item(ui, line);
        else if (ui->sub == NULL) ui->menu_line = -1;
        else ui->sub_line = -1;
        if (ui->menu_line != was || ui->sub_line != was_sub) ui_draw(ui);
        return nothing;
    }
    if (in_sub) return sub_line >= 0 && !ui->sub->dim[sub_line] ? pick(ui, ui->sub, sub_line) : nothing;
    if (line >= 0 && m->subs[line] && !m->dim[line]) {
        go_to_item(ui, line);
        ui_draw(ui);
        return nothing;
    }
    if (line >= 0 && !m->dim[line]) return pick(ui, m, line);
    if (in_menu && m->roomy) return nothing;        /* between the items, or on one that is dim */
    ui_menu_close(ui);                              /* beside it: that only closes it, */
    for (int i = 0; i < ui->menu_count && y < UI_MENU_BAR_H; i++) {     /* or opens another */
        int left = bar_x(ui, i);
        if (x >= left && x < left + bar_width(ui, i)) ui->open_menu = i;
    }
    ui_draw(ui);
    return nothing;
}

/* The next item that can be picked; `line` if there is no other. */
static int next_item(const struct ui_menu *m, int line, int way) {
    int from = line < 0 && way < 0 ? m->count : line;
    for (int step = 1; step <= m->count; step++) {
        int i = ((from + way * step) % m->count + m->count) % m->count;
        if (!m->dim[i]) return i;
    }
    return line;
}

bool ui_menu_key(struct ui *ui, int key, struct ui_action *out) {
    int x, y;
    const struct ui_menu *m = open_one(ui, &x, &y);
    int way = key == KEY_DOWN || key == KEY_RIGHT ? 1 : -1, line = ui->menu_line;
    bool across = key == KEY_LEFT || key == KEY_RIGHT;
    if (m == NULL || m->count == 0 || (key != '\n' && key != KEY_UP && key != KEY_DOWN && !across)) {
        ui_menu_close(ui);
        ui_draw(ui);
        return false;
    }
    if (ui->sub && ui->sub_line >= 0) {             /* the keys are in the one beside it */
        if (key == '\n') {
            *out = pick(ui, ui->sub, ui->sub_line);
            return true;
        }
        if (!across) ui->sub_line = next_item(ui->sub, ui->sub_line, way);
        if (key == KEY_LEFT) ui->sub_line = -1;
    } else if (line >= 0 && (key == '\n' || key == KEY_RIGHT) && m->subs[line] && !m->dim[line]) {
        if (ui->sub == NULL) go_to_item(ui, line);
        if (ui->sub) ui->sub_line = next_item(ui->sub, -1, 1);
    } else if (key == '\n') {
        if (line >= 0 && !m->dim[line]) {
            *out = pick(ui, m, line);
            return true;
        }
    } else if (across && ui->open_menu != UI_MENU_POPUP) {      /* another one of the bar */
        int to = (ui->open_menu + way + ui->menu_count) % ui->menu_count;
        ui_menu_close(ui);
        ui->open_menu = to;
    } else if (!across || line < m->strip) {        /* down from the strip is under it */
        if (line >= 0 && line < m->strip && key == KEY_DOWN) line = m->strip - 1;
        if (line >= 0 && line < m->strip && key == KEY_UP) line = 0;
        go_to_item(ui, next_item(m, line, way));
    }
    ui_draw(ui);
    return true;
}
