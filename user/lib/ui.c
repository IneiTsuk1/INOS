/* The toolkit (item 65): see ui.h. */
#include "ui_internal.h"
#include "icon.h"
#include "time.h"

#define MENU_W    160
#define DOUBLE_MS 400
#define WHEEL_LINES 3              /* for each step */
#define MARK 16                    /* the box of a check box, the circle of a radio button */
#define DRAG_AWAY 4                /* pixels: less is a click by an unsteady hand */
#define KNOB 12                    /* a slider's */

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static struct canvas canvas(struct ui *ui) {
    return (struct canvas){ ui->pixels, ui->width, ui->height, ui->width };
}

static void show(struct ui *ui, int x, int y, int w, int h) {
    window_update(ui->window, x, y, w, h);
}

static int width_of(const char *s) {
    return font_width(s, theme()->text_size);
}

/* Text cut to `width` pixels, in the middle of a line `h` high. */
static void text_in(struct canvas *c, int x, int y, int width, int h, const char *s, uint32_t colour) {
    int size = theme()->text_size;
    font_draw_in(c, x, y + (h - font_height(size)) / 2, width, s, colour, size);
}

#define ROUND 5                    /* the corners of buttons and boxes */

/* A box with a line around it. Its corners show what is behind it. */
static void box(struct canvas *p, int x, int y, int w, int h, int radius, uint32_t inside, uint32_t line) {
    canvas_round(p, x, y, w, h, radius, line, 255);
    canvas_round(p, x + 1, y + 1, w - 2, h - 2, radius - 1, inside, 255);
}

static int lines_shown(const struct ui_widget *w) {
    int n = (w->h - 4) / UI_LINE_H;
    return n > 0 ? n : 1;
}

/* ---- Scroll bars: in lists, icons, text areas and drawings ---------------------------------- */

struct scroll { int total, shown, track, knob, at; };

/* False if everything is in view: there is no bar. */
static bool scroll_of(const struct ui_widget *w, struct scroll *s) {
    if (w->kind == UI_LIST) *s = (struct scroll){ .total = w->count, .shown = lines_shown(w) };
    else if (w->kind == UI_ICONS) *s = (struct scroll){ .total = ui_icons_rows(w), .shown = ui_icons_rows_shown(w) };
    else if (w->kind == UI_TEXTAREA) *s = (struct scroll){ .total = ui_text_lines(w), .shown = ui_text_rows(w) };
    else if (w->kind == UI_DRAWING) *s = (struct scroll){ .total = w->max, .shown = w->h };
    else return false;
    if (s->total <= s->shown) return false;
    s->track = w->h - 4;
    s->knob = (int)((int64_t)s->track * s->shown / s->total);
    if (s->knob < 16) s->knob = 16;
    int top = w->top > s->total - s->shown ? s->total - s->shown : w->top;
    s->at = (int)((int64_t)(s->track - s->knob) * top / (s->total - s->shown));
    return true;
}

static void scroll_to_line(struct ui_widget *w, int line) {
    struct scroll s;
    int last = scroll_of(w, &s) ? s.total - s.shown : 0;
    w->top = line < 0 ? 0 : line > last ? last : line;
}

static void draw_scroll_bar(struct canvas *c, const struct ui_widget *w) {
    struct scroll s;
    if (scroll_of(w, &s)) canvas_round(c, w->x + w->w - UI_BAR_W + 3, w->y + 2 + s.at, UI_BAR_W - 6, s.knob, UI_BAR_W, theme()->edge, 255);
}

/* ---- Drawing ------------------------------------------------------------------------------ */

/* A disc `d` pixels across, with a soft edge. */
static void draw_disc(struct canvas *c, int x, int y, int d, uint32_t colour) {
    uint8_t cover[MARK * MARK];
    float middle = (float)d / 2;
    for (int i = 0; i < d * d; i++) {
        float dx = (float)(i % d) + 0.5f - middle, dy = (float)(i / d) + 0.5f - middle;
        float in = middle - sqrtf(dx * dx + dy * dy) + 0.5f;
        cover[i] = in <= 0 ? 0 : in >= 1 ? 255 : (uint8_t)(in * 255);
    }
    canvas_cover(c, x, y, d, d, cover, colour);
}

/* The first line of `s` when it is `width` wide: how many bytes, and in
   `next` where the line after it starts. */
static size_t first_line(const char *s, int width, const char **next) {
    size_t to_break = strcspn(s, "\n"), n = font_fit(s, to_break, width, theme()->text_size);
    if (n == to_break) {
        *next = s + n + (s[n] == '\n');
        return n;
    }
    size_t word = n;                            /* between words, if there are any */
    while (word > 0 && s[word] != ' ') word--;
    if (word > 0) n = word;
    if (n == 0) n = utf8_after(s, 0);           /* too narrow for anything: go on all the same */
    *next = s + n;
    while (**next == ' ') ++*next;
    return n;
}

int ui_label_lines(const char *text, int width) {
    int lines = 0;
    for (const char *s = text; *s; lines++) first_line(s, width, &s);
    return lines;
}

static void draw_label(struct canvas *c, const struct ui_widget *w, uint32_t ink) {
    const char *s = w->label ? w->label : "", *next;
    if (w->h < 2 * UI_LINE_H) {
        text_in(c, w->x, w->y, w->w, w->h, s, ink);
        return;
    }
    int size = theme()->text_size, down = (UI_LINE_H - font_height(size)) / 2;
    for (int y = w->y; *s && y + UI_LINE_H <= w->y + w->h; y += UI_LINE_H, s = next) {
        size_t n = first_line(s, w->w, &next);
        font_draw_part(c, w->x, y + down, s, n, ink, size);
    }
}

/* A slider's knob, from the left of the widget. */
static int knob_x(const struct ui_widget *w) {
    int range = w->max - w->min;
    return range > 0 ? (int)((int64_t)(w->w - KNOB) * (w->value - w->min) / range) : 0;
}

static void draw_widget(struct ui *ui, struct ui_widget *w, bool focused) {
    struct canvas p = canvas(ui);
    uint32_t outline = focused || w == ui->drop_on ? theme()->accent : theme()->edge;
    if (w->hidden || w->w <= 0 || w->h <= 0) return;
    const struct theme *th = theme();
    uint32_t ink = w->disabled ? th->dim : th->ink;
    canvas_fill(&p, w->x, w->y, w->w, w->h, th->face);      /* around round corners */
    switch (w->kind) {
    case UI_LABEL:
        draw_label(&p, w, ink);
        break;
    case UI_BUTTON: {
        if (w->icon) {                          /* flat, until it has the pointer's button or the keys */
            if (focused) canvas_round(&p, w->x, w->y, w->w, w->h, ROUND, th->accent, 255);
            if (focused) canvas_round(&p, w->x + 1, w->y + 1, w->w - 2, w->h - 2, ROUND - 1, th->face, 255);
            if (w->pressed || w->value) canvas_round(&p, w->x + 1, w->y + 1, w->w - 2, w->h - 2, ROUND - 1, th->pressed, 255);
            icon_draw(&p, w->x + (w->w - 16) / 2, w->y + (w->h - 16) / 2, 16, w->icon);
            if (w->disabled) canvas_fill_alpha(&p, w->x, w->y, w->w, w->h, th->face, 170);
            break;
        }
        box(&p, w->x, w->y, w->w, w->h, ROUND, w->pressed ? th->pressed : th->button, outline);
        const char *label = w->label ? w->label : "";
        int room = w->w - 8, wide = width_of(label);
        if (wide > room) wide = room;
        text_in(&p, w->x + (w->w - wide) / 2, w->y, wide, w->h, label, ink);
        break;
    }
    case UI_TEXTBOX: case UI_TEXTAREA:
        box(&p, w->x, w->y, w->w, w->h, ROUND, w->disabled ? th->face : th->field, outline);
        ui_text_draw(&p, w, focused);
        draw_scroll_bar(&p, w);
        break;
    case UI_CHECKBOX: case UI_RADIO: {
        int x = w->x + 1, y = w->y + (w->h - MARK) / 2;
        uint32_t inside = w->value && !w->disabled ? th->accent : th->field, edge = focused ? th->accent : th->edge;
        uint32_t mark = w->disabled ? th->dim : th->accent_ink;
        if (w->kind == UI_RADIO) {
            draw_disc(&p, x, y, MARK, edge);
            draw_disc(&p, x + 1, y + 1, MARK - 2, inside);
            if (w->value) draw_disc(&p, x + 5, y + 5, MARK - 10, mark);
        } else {
            box(&p, x, y, MARK, MARK, ROUND, inside, edge);
            for (int i = 0; i < 2 && w->value; i++) {
                canvas_line(&p, x + 3, y + 7 + i, x + 6, y + 10 + i, mark);
                canvas_line(&p, x + 6, y + 10 + i, x + 12, y + 4 + i, mark);
            }
        }
        const char *label = w->label ? w->label : "";
        text_in(&p, x + MARK + 7, w->y, w->w - MARK - 8, w->h, label, ink);
        if (focused) {                              /* also when it is on, and so blue anyway */
            int wide = width_of(label);
            if (wide > w->w - MARK - 8) wide = w->w - MARK - 8;
            canvas_fill(&p, x + MARK + 7, w->y + (w->h + UI_LINE_H) / 2 - 1, wide, 1, th->accent);
        }
        break;
    }
    case UI_SLIDER: {
        int at = knob_x(w), middle = w->y + w->h / 2;
        uint32_t colour = w->disabled ? th->edge : th->accent;
        canvas_round(&p, w->x, middle - 2, w->w, 4, 2, th->pressed, 255);
        canvas_round(&p, w->x, middle - 2, at, 4, 2, colour, 255);
        draw_disc(&p, w->x + at - 1, middle - KNOB / 2 - 1, KNOB + 2, focused ? th->ink : th->face);
        draw_disc(&p, w->x + at, middle - KNOB / 2, KNOB, colour);
        break;
    }
    case UI_PROGRESS: {
        int done = w->value < w->min ? 0 : w->value > w->max ? w->max - w->min : w->value - w->min;
        int range = w->max - w->min;
        box(&p, w->x, w->y, w->w, w->h, ROUND, th->field, th->edge);
        if (range > 0) canvas_round(&p, w->x + 2, w->y + 2, (int)((int64_t)(w->w - 4) * done / range), w->h - 4, ROUND - 2, th->accent, 255);
        break;
    }
    case UI_DRAWING: {
        struct canvas part = canvas_part(&p, w->x, w->y, w->w, w->h);
        if (part.width == w->w && part.height == w->h) w->draw(&part, w);
        draw_scroll_bar(&p, w);
        break;
    }
    case UI_ICONS:
        ui_icons_draw(&p, w, focused);
        draw_scroll_bar(&p, w);
        break;
    case UI_LIST: {
        box(&p, w->x, w->y, w->w, w->h, ROUND, th->field, outline);
        int shown = lines_shown(w);
        for (int i = 0; i < shown && w->top + i < w->count; i++) {
            int line = w->top + i, ly = w->y + 2 + i * UI_LINE_H;
            bool chosen = line == w->selected;
            if (chosen) canvas_round(&p, w->x + 2, ly, w->w - 2 - (w->count > shown ? UI_BAR_W : 2), UI_LINE_H, ROUND - 1,
                                     focused ? th->accent : th->pressed, 255);
            text_in(&p, w->x + 6, ly, w->w - 8 - UI_BAR_W, UI_LINE_H, w->items[line],
                    chosen && focused ? th->accent_ink : ink);
        }
        draw_scroll_bar(&p, w);
        break;
    }
    }
}

static void draw_menu_bar(struct ui *ui) {
    struct canvas p = canvas(ui);
    if (ui->menu_count == 0) return;
    canvas_fill(&p, 0, UI_MENU_BAR_H - 1, ui->width, 1, theme()->button);
    int x = 6;
    for (int i = 0; i < ui->menu_count; i++) {
        int w = width_of(ui->menus[i].title) + 16;
        if (i == ui->open_menu) canvas_round(&p, x, 0, w, UI_MENU_BAR_H - 1, ROUND, theme()->accent, 255);
        text_in(&p, x + 8, 0, w, UI_MENU_BAR_H - 1, ui->menus[i].title, i == ui->open_menu ? theme()->accent_ink : theme()->ink);
        x += w;
    }
}

static int menu_x(struct ui *ui, int menu) {
    int x = 6;
    for (int i = 0; i < menu; i++) x += width_of(ui->menus[i].title) + 16;
    return x;
}

#define POPUP 1000                 /* open_menu, when it is not one of the menu bar's */

/* The menu that is open, or NULL, and where it is. */
static const struct ui_menu *open_one(struct ui *ui, int *x, int *y) {
    if (ui->open_menu < 0) return NULL;
    *x = ui->open_menu == POPUP ? ui->popup_x : menu_x(ui, ui->open_menu);
    *y = ui->open_menu == POPUP ? ui->popup_y : UI_MENU_BAR_H;
    return ui->open_menu == POPUP ? ui->popup : &ui->menus[ui->open_menu];
}

/* Its item at (x, y), or -1. */
static int menu_item_at(struct ui *ui, int x, int y) {
    int left, top;
    const struct ui_menu *m = open_one(ui, &left, &top);
    if (m == NULL || x < left || x >= left + MENU_W || y < top + 2) return -1;
    int line = (y - top - 2) / UI_LINE_H;
    return line < m->count ? line : -1;
}

static void draw_open_menu(struct ui *ui) {
    int x, y;
    const struct ui_menu *m = open_one(ui, &x, &y);
    if (m == NULL) return;
    struct canvas p = canvas(ui);
    const struct theme *th = theme();
    box(&p, x, y, MENU_W, m->count * UI_LINE_H + 4, ROUND, th->field, th->edge);
    for (int i = 0; i < m->count; i++) {
        bool here = i == ui->menu_line;
        if (here) canvas_round(&p, x + 2, y + 2 + i * UI_LINE_H, MENU_W - 4, UI_LINE_H, ROUND - 1, th->accent, 255);
        text_in(&p, x + 8, y + 2 + i * UI_LINE_H, MENU_W - 16, UI_LINE_H, m->items[i], here ? th->accent_ink : th->ink);
    }
}

void ui_popup(struct ui *ui, const struct ui_menu *menu) {
    int h = menu->count * UI_LINE_H + 4;
    ui->popup = menu;
    ui->popup_x = ui->press_x + MENU_W <= ui->width ? ui->press_x : ui->width - MENU_W;
    ui->popup_y = ui->press_y + h <= ui->height ? ui->press_y : ui->height - h;
    if (ui->popup_x < 0) ui->popup_x = 0;
    if (ui->popup_y < 0) ui->popup_y = 0;
    ui->open_menu = POPUP;
    ui->menu_line = -1;
    ui_draw(ui);
}

void ui_draw(struct ui *ui) {
    struct canvas p = canvas(ui);
    canvas_fill(&p, 0, 0, ui->width, ui->height, theme()->face);
    draw_menu_bar(ui);
    for (int i = 0; i < ui->count; i++) draw_widget(ui, ui->widgets[i], i == ui->focus);
    draw_open_menu(ui);
    show(ui, 0, 0, ui->width, ui->height);
}

void ui_redraw(struct ui *ui, struct ui_widget *w) {
    if (ui->open_menu >= 0) {                       /* it may be under the menu: all of it */
        ui_draw(ui);
        return;
    }
    for (int i = 0; i < ui->count; i++) {
        if (ui->widgets[i] != w) continue;
        draw_widget(ui, w, i == ui->focus);
        show(ui, w->x, w->y, w->w, w->h);           /* only this widget (item 62) */
    }
}

static int open_ui(struct ui *ui, struct ui *owner, const char *title, int width, int height, int flags) {
    memset(ui, 0, sizeof(*ui));
    ui->focus = ui->open_menu = ui->held = ui->last_click_line = ui->menu_line = -1;
    ui->window = owner ? window_dialog(owner->window, width, height, title, flags)
                       : window_create(width, height, title, flags);
    if (ui->window < 0) return -1;
    ui->pixels = window_map(ui->window, width, height);
    if (ui->pixels == NULL) {
        window_close(ui->window);
        return -1;
    }
    ui->width = width;
    ui->height = height;
    return 0;
}

int ui_open(struct ui *ui, const char *title, int width, int height, int flags) {
    return open_ui(ui, NULL, title, width, height, flags);
}

int ui_open_dialog(struct ui *ui, struct ui *owner, const char *title, int width, int height, int flags) {
    return open_ui(ui, owner, title, width, height, flags);
}

void ui_close(struct ui *ui) {
    window_unmap(ui->pixels, ui->width, ui->height);
    window_close(ui->window);
}

static bool takes_keys(const struct ui_widget *w) {
    return w->kind != UI_LABEL && w->kind != UI_PROGRESS && !w->hidden && !w->disabled;
}

void ui_add(struct ui *ui, struct ui_widget *w) {
    if (ui->count == UI_MAX_WIDGETS) return;
    ui->widgets[ui->count++] = w;
    if (ui->focus < 0 && takes_keys(w)) ui->focus = ui->count - 1;
}

void ui_place(struct ui_widget *w, int x, int y, int width, int height) {
    w->x = x;
    w->y = y;
    w->w = width;
    w->h = height;
}

void ui_menus(struct ui *ui, struct ui_menu *menus, int count) {
    ui->menus = menus;
    ui->menu_count = count;
}

void ui_list_set(struct ui_widget *list, const char *const *items, int count) {
    list->items = items;
    list->count = count;
    list->top = 0;
    list->selected = count > 0 ? 0 : -1;
}

void ui_text_free(struct ui_widget *area) {
    free(area->area);
    area->area = NULL;
    area->area_length = area->area_room = area->cursor = area->anchor = 0;
}

static bool inside(const struct ui_widget *w, int x, int y) {
    return !w->hidden && x >= w->x && y >= w->y && x < w->x + w->w && y < w->y + w->h;
}

static void set_focus(struct ui *ui, int index) {
    if (index == ui->focus) return;
    int old = ui->focus;
    ui->focus = index;
    if (old >= 0) ui_redraw(ui, ui->widgets[old]);
    if (index >= 0) ui_redraw(ui, ui->widgets[index]);
}

void ui_focus(struct ui *ui, const struct ui_widget *w) {
    for (int i = 0; i < ui->count; i++) if (ui->widgets[i] == w) set_focus(ui, i);
}

/* Keep the chosen line in view. */
static void scroll_to(struct ui_widget *w) {
    int shown = lines_shown(w);
    if (w->selected < w->top) w->top = w->selected;
    if (w->selected >= w->top + shown) w->top = w->selected - shown + 1;
    if (w->top < 0) w->top = 0;
}

static struct ui_action act(enum ui_action_kind kind, struct ui_widget *w, int id) {
    return (struct ui_action){ .kind = kind, .widget = w, .id = id };
}

/* The same, with a place in the widget. */
static struct ui_action act_at(enum ui_action_kind kind, struct ui_widget *w, int id, int x, int y) {
    struct ui_action a = act(kind, w, id);
    a.x = x - w->x;
    a.y = y - w->y;
    return a;
}

/* A check box, radio button or slider gets a new value. */
static struct ui_action set_value(struct ui *ui, struct ui_widget *w, int value) {
    if (value < w->min) value = w->min;
    if (w->kind == UI_SLIDER && value > w->max) value = w->max;
    if (value == w->value) return act(UI_NOTHING, w, value);
    for (int i = 0; i < ui->count && w->kind == UI_RADIO; i++) {
        struct ui_widget *other = ui->widgets[i];
        if (other->kind != UI_RADIO || other->group != w->group || !other->value) continue;
        other->value = 0;                       /* only one is on */
        ui_redraw(ui, other);
    }
    w->value = value;
    ui_redraw(ui, w);
    return act(UI_CHANGED, w, value);
}

/* The arrows: the next radio button of the group, `way` 1 or -1. */
static struct ui_action next_radio(struct ui *ui, int way) {
    int group = ui->widgets[ui->focus]->group;
    for (int step = 1; step < ui->count; step++) {
        int i = (ui->focus + way * step + ui->count * 2) % ui->count;
        struct ui_widget *w = ui->widgets[i];
        if (w->kind != UI_RADIO || w->group != group || !takes_keys(w)) continue;
        set_focus(ui, i);
        return set_value(ui, w, 1);
    }
    return act(UI_NOTHING, NULL, 0);
}

/* After something happened to a text: show it, and say if it changed. */
static struct ui_action show_text(struct ui *ui, struct ui_widget *w) {
    bool edited = w->edited;
    w->edited = false;
    ui_redraw(ui, w);
    return act(edited ? UI_CHANGED : UI_NOTHING, w, 0);
}

static struct ui_action key_for(struct ui *ui, int key, int modifiers) {
    if (key == '\t') {                              /* the next widget that takes keys */
        int way = modifiers & INPUT_SHIFT ? -1 : 1, from = ui->focus < 0 ? 0 : ui->focus;
        for (int step = 1; step <= ui->count; step++) {
            int i = (from + way * step + ui->count) % ui->count;
            if (takes_keys(ui->widgets[i])) {
                set_focus(ui, i);
                break;
            }
        }
        return act(UI_NOTHING, NULL, 0);
    }
    struct ui_action unused = { .kind = UI_KEY, .key = key, .modifiers = modifiers };
    struct ui_widget *w = ui->focus >= 0 ? ui->widgets[ui->focus] : NULL;
    if (w == NULL || !takes_keys(w)) return unused;
    unused.widget = w;
    switch (w->kind) {
    case UI_BUTTON:
        if (key == '\n' || key == ' ') return act(UI_CLICKED, w, 0);
        break;
    case UI_TEXTBOX: case UI_TEXTAREA:
        if (key == '\n' && w->kind == UI_TEXTBOX) return act(UI_ENTERED, w, 0);
        if (!ui_text_key(ui, w, key, modifiers)) return unused;
        return show_text(ui, w);
    case UI_CHECKBOX:
        if (key == ' ' || key == '\n') return set_value(ui, w, !w->value);
        break;
    case UI_RADIO:
        if (key == ' ' || key == '\n') return set_value(ui, w, 1);
        if (key == KEY_DOWN || key == KEY_RIGHT) return next_radio(ui, 1);
        if (key == KEY_UP || key == KEY_LEFT) return next_radio(ui, -1);
        break;
    case UI_SLIDER: {
        int step = (w->max - w->min) / 20 > 0 ? (w->max - w->min) / 20 : 1;
        if (key == KEY_LEFT || key == KEY_DOWN) return set_value(ui, w, w->value - step);
        if (key == KEY_RIGHT || key == KEY_UP) return set_value(ui, w, w->value + step);
        if (key == KEY_HOME) return set_value(ui, w, w->min);
        if (key == KEY_END) return set_value(ui, w, w->max);
        break;
    }
    case UI_LIST: {
        if (w->count == 0) break;
        if (key == '\n' && w->selected >= 0) return act(UI_OPENED, w, w->selected);
        int was = w->selected, page = lines_shown(w);
        if (key == KEY_UP) w->selected--;
        else if (key == KEY_DOWN) w->selected++;
        else if (key == KEY_PAGE_UP) w->selected -= page;
        else if (key == KEY_PAGE_DOWN) w->selected += page;
        else if (key == KEY_HOME) w->selected = 0;
        else if (key == KEY_END) w->selected = w->count - 1;
        else break;
        if (w->selected < 0) w->selected = 0;
        if (w->selected >= w->count) w->selected = w->count - 1;
        scroll_to(w);
        ui_redraw(ui, w);
        return act(w->selected != was ? UI_SELECTED : UI_NOTHING, w, w->selected);
    }
    case UI_ICONS: {
        int was = w->selected;
        if (key == '\n' && was >= 0) return act(UI_OPENED, w, was);
        if (!ui_icons_key(w, key, modifiers)) return unused;
        ui_redraw(ui, w);
        return act(UI_SELECTED, w, w->selected);
    }
    case UI_LABEL: case UI_PROGRESS: case UI_DRAWING:
        break;
    }
    return unused;
}

/* The mouse moved with the button down since it was on widget `held`. */
static struct ui_action dragged(struct ui *ui, int x, int y) {
    struct ui_widget *w = ui->widgets[ui->held];
    struct scroll s;
    bool far = abs(x - ui->press_x) > DRAG_AWAY || abs(y - ui->press_y) > DRAG_AWAY;
    if (ui->on_bar && scroll_of(w, &s)) {
        int room = s.track - s.knob, at = y - w->y - 2 - ui->bar_grab;
        if (room > 0) scroll_to_line(w, (int)(((int64_t)at * (s.total - s.shown) + room / 2) / room));
        ui_redraw(ui, w);
    } else if (w->kind == UI_SLIDER) {
        int room = w->w - KNOB, at = x - w->x - KNOB / 2;
        if (at < 0) at = 0;
        if (room > 0) return set_value(ui, w, w->min + (int)(((int64_t)at * (w->max - w->min) + room / 2) / room));
    } else if (w->kind == UI_DRAWING) {
        struct ui_action a = act(UI_PULLED, w, 0);
        a.x = x - ui->press_x;
        a.y = y - ui->press_y;
        ui->press_x = x;
        ui->press_y = y;
        if (a.x || a.y) ui->may_choose = false;     /* not a click any more */
        return a.x || a.y ? a : act(UI_NOTHING, w, 0);
    } else if (ui->may_drag) {
        /* The desktop has the mouse from here, until EVENT_DRAG_END. */
        if (far && ui_text_drag(ui, w)) ui->dragged = w;
        if (far) ui->held = -1;
    } else if (w->kind == UI_TEXTBOX || w->kind == UI_TEXTAREA) {
        ui_text_press(w, x, y, true);
        ui_redraw(ui, w);
    } else if ((w->kind == UI_LIST || w->kind == UI_ICONS) && w->draggable && far && w->selected >= 0) {
        ui->held = -1;
        return act(UI_DRAGGED, w, w->selected);
    }
    return act(UI_NOTHING, w, 0);
}

/* The same place twice, quickly? */
static bool double_click(struct ui *ui, int x, int y) {
    int64_t t = now_ms();
    bool twice = t - ui->last_click_ms < DOUBLE_MS && abs(x - ui->last_click_x) < 5 && abs(y - ui->last_click_y) < 5;
    ui->last_click_ms = twice ? 0 : t;          /* a third click starts again */
    ui->last_click_x = x;
    ui->last_click_y = y;
    return twice;
}

static struct ui_action wheel_for(struct ui *ui, int x, int y, int steps) {
    for (int i = 0; i < ui->count && ui->open_menu < 0; i++) {
        struct ui_widget *w = ui->widgets[i];
        if (inside(w, x, y) && w->kind == UI_DRAWING) return act_at(UI_WHEEL, w, steps, x, y);
        if (!inside(w, x, y) || (w->kind != UI_LIST && w->kind != UI_ICONS && w->kind != UI_TEXTAREA)) continue;
        scroll_to_line(w, w->top + steps * WHEEL_LINES);
        ui_redraw(ui, w);
    }
    return act(UI_NOTHING, NULL, 0);
}

static struct ui_action mouse_for(struct ui *ui, int x, int y, int buttons, int modifiers) {
    bool down = (buttons & MOUSE_LEFT) && !(ui->last_buttons & MOUSE_LEFT);
    bool up = !(buttons & MOUSE_LEFT) && (ui->last_buttons & MOUSE_LEFT);
    bool right = (buttons & MOUSE_RIGHT) && !(ui->last_buttons & MOUSE_RIGHT);
    ui->last_buttons = buttons;

    if (ui->open_menu >= 0 && !down && !right) {    /* the item under the pointer is lit */
        int line = menu_item_at(ui, x, y);
        if (line == ui->menu_line) return act(UI_NOTHING, NULL, 0);
        ui->menu_line = line;
        ui_draw(ui);
        return act(UI_NOTHING, NULL, 0);
    }
    if (down || right) {                            /* the menu bar, and an open menu */
        bool on_bar = ui->menu_count > 0 && y < UI_MENU_BAR_H;
        if (ui->open_menu >= 0) {
            int line = menu_item_at(ui, x, y), mx, my;
            const struct ui_menu *m = open_one(ui, &mx, &my);
            ui->open_menu = ui->menu_line = -1;
            ui_draw(ui);
            if (line >= 0) return act(UI_MENU, NULL, m->ids[line]);
            if (!on_bar) return act(UI_NOTHING, NULL, 0);   /* a click that only closes it */
        }
        if (on_bar) {
            for (int i = 0; i < ui->menu_count; i++) {
                int mx = menu_x(ui, i), w = width_of(ui->menus[i].title) + 16;
                if (x >= mx && x < mx + w) {
                    ui->open_menu = i;
                    ui->menu_line = -1;
                    ui_draw(ui);
                }
            }
            return act(UI_NOTHING, NULL, 0);
        }
    }

    if (right && ui->held < 0) {
        struct ui_widget *w = NULL;
        for (int i = 0; i < ui->count && w == NULL; i++) if (inside(ui->widgets[i], x, y)) w = ui->widgets[i];
        ui->press_x = x;
        ui->press_y = y;
        if (w == NULL || !takes_keys(w)) return act(UI_CONTEXT, NULL, -1);
        ui_focus(ui, w);
        if (w->kind != UI_LIST && w->kind != UI_ICONS) return act_at(UI_CONTEXT, w, -1, x, y);
        int line = w->kind == UI_ICONS ? ui_icons_at(w, x, y) : w->top + (y - w->y - 2) / UI_LINE_H;
        if (line >= w->count) line = -1;
        if (w->kind == UI_ICONS) ui_icons_press(w, line, 0);
        else if (line >= 0) w->selected = line;
        ui_redraw(ui, w);
        return act(UI_CONTEXT, w, line);
    }

    if (down) {
        for (int i = 0; i < ui->count; i++) {
            struct ui_widget *w = ui->widgets[i];
            if (!inside(w, x, y) || !takes_keys(w)) continue;
            ui->held = i;
            ui->may_drag = ui->may_choose = false;
            ui->press_x = x;
            ui->press_y = y;
            set_focus(ui, i);
            struct scroll s;
            ui->on_bar = x >= w->x + w->w - UI_BAR_W && scroll_of(w, &s);
            if (ui->on_bar) {                       /* its knob, or the place it should go to */
                int at = y - w->y - 2 - s.at;
                ui->bar_grab = at >= 0 && at < s.knob ? at : s.knob / 2;
                return dragged(ui, x, y);
            }
            if (w->kind == UI_DRAWING) ui->may_choose = true;
            if (w->kind == UI_BUTTON) {
                w->pressed = true;
                ui_redraw(ui, w);
            } else if (w->kind == UI_TEXTBOX || w->kind == UI_TEXTAREA) {
                /* On selected text it may be the start of a drag: wait and see. */
                ui->may_drag = !(modifiers & INPUT_SHIFT) && ui_text_in_selection(w, ui_text_at(w, x, y));
                if (!ui->may_drag) ui_text_press(w, x, y, modifiers & INPUT_SHIFT);
                if (double_click(ui, x, y)) {
                    if (ui->may_drag) ui_text_press(w, x, y, false);
                    ui->may_drag = false;
                    ui_text_select_word(w);
                    ui->held = -1;                  /* moving a little must not undo that */
                }
                ui_redraw(ui, w);
            } else if (w->kind == UI_SLIDER) {
                return dragged(ui, x, y);
            } else if (w->kind == UI_ICONS) {
                int item = ui_icons_at(w, x, y);
                bool twice = double_click(ui, x, y) && item == ui->last_click_line;
                ui->last_click_line = item;
                ui->may_choose = !ui_icons_press(w, item, modifiers);
                if (item < 0) ui->held = -1;        /* there is nothing to drag */
                ui_redraw(ui, w);
                if (twice && item >= 0) {
                    ui->held = ui->last_click_line = -1;
                    return act(UI_OPENED, w, item);
                }
                return act(UI_SELECTED, w, item);
            } else if (w->kind == UI_LIST) {
                int line = w->top + (y - w->y - 2) / UI_LINE_H;
                if (line < 0 || line >= w->count) {
                    ui->held = -1;                  /* there is nothing to drag */
                    return act(UI_NOTHING, w, 0);
                }
                bool twice = double_click(ui, x, y) && line == ui->last_click_line;
                ui->last_click_line = line;
                int was = w->selected;
                w->selected = line;
                ui_redraw(ui, w);
                if (twice) {
                    ui->last_click_line = -1;
                    return act(UI_OPENED, w, line);
                }
                return act(line != was ? UI_SELECTED : UI_NOTHING, w, line);
            }
            return act(UI_NOTHING, w, 0);
        }
    }
    if (!down && !up && ui->held >= 0 && (buttons & MOUSE_LEFT)) return dragged(ui, x, y);
    if (up && ui->held >= 0) {
        struct ui_widget *w = ui->widgets[ui->held];
        ui->held = -1;
        if (w->kind == UI_BUTTON && w->pressed) {
            w->pressed = false;
            ui_redraw(ui, w);
            if (inside(w, x, y)) return act(UI_CLICKED, w, 0);   /* let go on it: pressed */
        } else if ((w->kind == UI_CHECKBOX || w->kind == UI_RADIO) && inside(w, x, y)) {
            return set_value(ui, w, w->kind == UI_RADIO ? 1 : !w->value);
        } else if (w->kind == UI_DRAWING) {
            if (ui->may_choose && inside(w, x, y)) return act_at(UI_CLICKED, w, 0, x, y);
        } else if (w->kind == UI_ICONS) {
            if (!ui->may_choose || ui->on_bar) return act(UI_NOTHING, w, 0);
            ui_choose(w, w->selected);
            ui_redraw(ui, w);
            return act(UI_SELECTED, w, w->selected);
        } else if (ui->may_drag) {                  /* only a click after all */
            ui_text_press(w, x, y, false);
            ui_redraw(ui, w);
        }
    }
    return act(UI_NOTHING, NULL, 0);
}

/* ---- What is dragged over the window ------------------------------------------------------ */

static bool is_text(const struct ui_widget *w) {
    return w->kind == UI_TEXTBOX || w->kind == UI_TEXTAREA;
}

/* The widget there, if it takes this. Text goes into any text, and so do the
   names of files unless the program wants those itself. */
static struct ui_widget *drop_target(struct ui *ui, int x, int y, int kind) {
    if (ui->open_menu >= 0) return NULL;
    for (int i = 0; i < ui->count; i++) {
        struct ui_widget *w = ui->widgets[i];
        if (!inside(w, x, y) || w->disabled) continue;
        if ((w->drops & kind) || (is_text(w) && ui_text_can_edit(w))) return w;
    }
    return NULL;
}

/* Show where it would go; w NULL: nowhere. */
static void show_drop(struct ui *ui, struct ui_widget *w, int at) {
    struct ui_widget *old = ui->drop_on;
    if (w == old && (w == NULL || w->drop_at == at)) return;
    ui->drop_on = w;
    if (old) old->drop_at = 0;
    if (w) w->drop_at = at;
    if (old && old != w) ui_redraw(ui, old);
    if (w) ui_redraw(ui, w);
}

static struct ui_action dropped(struct ui *ui, const struct window_event *e) {
    struct ui_widget *w = drop_target(ui, e->x, e->y, e->kind);
    show_drop(ui, NULL, 0);
    if (w == NULL) return act(UI_NOTHING, NULL, 0);
    if (w->drops & e->kind) {
        struct ui_action a = act(UI_DROPPED, w, e->kind);
        a.key = w->kind == UI_ICONS ? ui_icons_at(w, e->x, e->y) : -1;
        a.modifiers = e->modifiers;
        return a;
    }
    size_t length;
    char *text = drag_take(ui->window, &length);
    if (text == NULL) return act(UI_NOTHING, NULL, 0);
    while (w->kind == UI_TEXTBOX && length > 0 && text[length - 1] == '\n') length--;   /* after a file's name */
    ui_text_drop(w, ui_text_at(w, e->x, e->y), text, length, ui->dragged == w && !(e->modifiers & INPUT_CTRL));
    free(text);
    ui_focus(ui, w);
    return show_text(ui, w);
}

struct ui_action ui_wait(struct ui *ui, uint64_t ms) {
    struct window_event e;
    int64_t until = now_ms() + (int64_t)ms;
    for (;;) {
        int64_t left = until - now_ms();
        if (left <= 0 || window_event(ui->window, &e, (uint64_t)left) != 1) return act(UI_NOTHING, NULL, 0);
        struct ui_action a = act(UI_NOTHING, NULL, 0);
        if (e.type == EVENT_CLOSE) return act(UI_CLOSED, NULL, 0);
        if (e.type == EVENT_KEY) {
            if (ui->open_menu >= 0 && e.key == 27) {    /* Esc closes a menu */
                ui->open_menu = ui->menu_line = -1;
                ui_draw(ui);
                continue;
            }
            a = key_for(ui, e.key, e.modifiers);
        } else if (e.type == EVENT_MOUSE) {
            a = mouse_for(ui, e.x, e.y, e.buttons, e.modifiers);
        } else if (e.type == EVENT_WHEEL) {
            a = wheel_for(ui, e.x, e.y, e.wheel);
        } else if (e.type == EVENT_PASTE) {
            size_t length;
            struct ui_widget *w = ui->focus >= 0 ? ui->widgets[ui->focus] : NULL;
            if (w == NULL || !is_text(w)) return act(UI_PASTED, w, 0);
            char *pasted = clipboard_take(ui->window, &length);
            if (w && pasted && takes_keys(w) && (w->kind == UI_TEXTBOX || w->kind == UI_TEXTAREA)) {
                ui_text_paste(w, pasted, length);
                a = show_text(ui, w);
            }
            free(pasted);
        } else if (e.type == EVENT_RESIZE) {
            if (window_resize(ui->window, e.x, e.y) < 0) continue;
            uint32_t *pixels = window_map(ui->window, e.x, e.y);
            if (pixels == NULL) continue;
            window_unmap(ui->pixels, ui->width, ui->height);
            ui->pixels = pixels;
            ui->width = e.x;
            ui->height = e.y;
            ui->open_menu = ui->menu_line = -1;
            return act(UI_RESIZED, NULL, 0);        /* the program places, then ui_draw */
        } else if (e.type == EVENT_THEME) {
            ui_draw(ui);
            return act(UI_THEME, NULL, 0);
        } else if (e.type == EVENT_DRAG) {
            struct ui_widget *w = drop_target(ui, e.x, e.y, e.kind);
            int at = w && is_text(w) && !(w->drops & e.kind) ? ui_text_at(w, e.x, e.y) + 1
                   : w && w->kind == UI_ICONS ? ui_icons_at(w, e.x, e.y) + 1 : 0;
            show_drop(ui, w, at);
            drag_accept(ui->window, w != NULL);
        } else if (e.type == EVENT_DRAG_LEAVE) {
            show_drop(ui, NULL, 0);
        } else if (e.type == EVENT_DROP) {
            a = dropped(ui, &e);
        } else if (e.type == EVENT_DRAG_END) {
            ui->dragged = NULL;
            ui->held = -1;
            ui->last_buttons = 0;                   /* the desktop saw it go up */
        }
        if (a.kind != UI_NOTHING) return a;
    }
}
