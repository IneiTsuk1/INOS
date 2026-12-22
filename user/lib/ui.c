/* The toolkit (item 65): see ui.h. */
#include "ui.h"
#include "canvas.h"
#include "font.h"
#include "theme.h"
#include "time.h"
#include "utf8.h"

#define MENU_W    160
#define DOUBLE_MS 400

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

static void frame(struct canvas *p, int x, int y, int w, int h, uint32_t colour) {
    canvas_fill(p, x, y, w, 1, colour);
    canvas_fill(p, x, y + h - 1, w, 1, colour);
    canvas_fill(p, x, y, 1, h, colour);
    canvas_fill(p, x + w - 1, y, 1, h, colour);
}

static int lines_shown(const struct ui_widget *w) {
    int n = (w->h - 4) / UI_LINE_H;
    return n > 0 ? n : 1;
}

/* What a text box shows, and where its cursor is in that: stars for a
   password, one for each character. */
static const char *shown_text(const struct ui_widget *w, char stars[UI_TEXT_MAX], size_t *cursor) {
    *cursor = (size_t)w->cursor;
    if (!w->secret) return w->text;
    size_t n = utf8_count(w->text, strlen(w->text));
    *cursor = utf8_count(w->text, (size_t)w->cursor);
    memset(stars, '*', n);
    stars[n] = '\0';
    return stars;
}

/* How far its text is moved to the left, to keep the cursor in view. */
static int text_slide(const struct ui_widget *w, const char *shown, size_t cursor) {
    int over = font_width_of(shown, cursor, theme()->text_size) + 2 - (w->w - 10);
    return over > 0 ? over : 0;
}

static void draw_widget(struct ui *ui, struct ui_widget *w, bool focused) {
    struct canvas p = canvas(ui);
    if (w->hidden || w->w <= 0 || w->h <= 0) return;
    const struct theme *th = theme();
    switch (w->kind) {
    case UI_LABEL:
        canvas_fill(&p, w->x, w->y, w->w, w->h, th->face);
        text_in(&p, w->x, w->y, w->w, w->h, w->label ? w->label : "", th->ink);
        break;
    case UI_BUTTON: {
        canvas_fill(&p, w->x, w->y, w->w, w->h, w->pressed ? th->pressed : th->button);
        frame(&p, w->x, w->y, w->w, w->h, focused ? th->accent : th->edge);
        const char *label = w->label ? w->label : "";
        int room = w->w - 8, wide = width_of(label);
        if (wide > room) wide = room;
        text_in(&p, w->x + (w->w - wide) / 2, w->y, wide, w->h, label, th->ink);
        break;
    }
    case UI_TEXTBOX: {
        canvas_fill(&p, w->x, w->y, w->w, w->h, th->field);
        frame(&p, w->x, w->y, w->w, w->h, focused ? th->accent : th->edge);
        char stars[UI_TEXT_MAX];
        size_t at;
        const char *shown = shown_text(w, stars, &at);
        int slide = text_slide(w, shown, at), size = th->text_size, high = font_height(size);
        struct canvas inside = canvas_part(&p, w->x + 5, w->y + 1, w->w - 10, w->h - 2);
        int ty = (w->h - 2 - high) / 2;
        font_draw(&inside, -slide, ty, shown, th->ink, size);
        if (focused) canvas_fill(&inside, font_width_of(shown, at, size) - slide, ty, 1, high, th->ink);
        break;
    }
    case UI_LIST: {
        canvas_fill(&p, w->x, w->y, w->w, w->h, th->field);
        frame(&p, w->x, w->y, w->w, w->h, focused ? th->accent : th->edge);
        int shown = lines_shown(w);
        for (int i = 0; i < shown && w->top + i < w->count; i++) {
            int line = w->top + i, ly = w->y + 2 + i * UI_LINE_H;
            bool chosen = line == w->selected;
            if (chosen) canvas_fill(&p, w->x + 2, ly, w->w - 4, UI_LINE_H, focused ? th->accent : th->pressed);
            text_in(&p, w->x + 6, ly, w->w - 14, UI_LINE_H, w->items[line], chosen && focused ? th->accent_ink : th->ink);
        }
        if (w->count > shown) {                     /* where we are in the list */
            int track = w->h - 4, knob = track * shown / w->count;
            if (knob < 8) knob = 8;
            int at = (track - knob) * w->top / (w->count - shown);
            canvas_fill(&p, w->x + w->w - 6, w->y + 2 + at, 4, knob, th->edge);
        }
        break;
    }
    }
}

static void draw_menu_bar(struct ui *ui) {
    struct canvas p = canvas(ui);
    if (ui->menu_count == 0) return;
    canvas_fill(&p, 0, 0, ui->width, UI_MENU_BAR_H, theme()->button);
    canvas_fill(&p, 0, UI_MENU_BAR_H - 1, ui->width, 1, theme()->edge);
    int x = 6;
    for (int i = 0; i < ui->menu_count; i++) {
        int w = width_of(ui->menus[i].title) + 16;
        if (i == ui->open_menu) canvas_fill(&p, x, 0, w, UI_MENU_BAR_H - 1, theme()->accent);
        text_in(&p, x + 8, 0, w, UI_MENU_BAR_H - 1, ui->menus[i].title, i == ui->open_menu ? theme()->accent_ink : theme()->ink);
        x += w;
    }
}

static int menu_x(struct ui *ui, int menu) {
    int x = 6;
    for (int i = 0; i < menu; i++) x += width_of(ui->menus[i].title) + 16;
    return x;
}

static void draw_open_menu(struct ui *ui) {
    if (ui->open_menu < 0) return;
    struct canvas p = canvas(ui);
    struct ui_menu *m = &ui->menus[ui->open_menu];
    int x = menu_x(ui, ui->open_menu), y = UI_MENU_BAR_H, h = m->count * UI_LINE_H + 4;
    canvas_fill(&p, x, y, MENU_W, h, theme()->field);
    frame(&p, x, y, MENU_W, h, theme()->edge);
    for (int i = 0; i < m->count; i++) text_in(&p, x + 8, y + 2 + i * UI_LINE_H, MENU_W - 16, UI_LINE_H, m->items[i], theme()->ink);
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

int ui_open(struct ui *ui, const char *title, int width, int height, int flags) {
    memset(ui, 0, sizeof(*ui));
    ui->focus = ui->open_menu = ui->held = ui->last_click_line = -1;
    ui->window = window_create(width, height, title, flags);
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

void ui_close(struct ui *ui) {
    window_unmap(ui->pixels, ui->width, ui->height);
    window_close(ui->window);
}

void ui_add(struct ui *ui, struct ui_widget *w) {
    if (ui->count == UI_MAX_WIDGETS) return;
    ui->widgets[ui->count++] = w;
    if (ui->focus < 0 && w->kind != UI_LABEL) ui->focus = ui->count - 1;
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

void ui_text_set(struct ui_widget *box, const char *text) {
    strncpy(box->text, text, UI_TEXT_MAX - 1);
    box->text[UI_TEXT_MAX - 1] = '\0';
    box->cursor = (int)strlen(box->text);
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
    return (struct ui_action){ kind, w, id, 0 };
}

static struct ui_action key_for(struct ui *ui, int key) {
    if (key == '\t') {                              /* the next widget that takes keys */
        for (int step = 1; step <= ui->count; step++) {
            int i = (ui->focus + step) % ui->count;
            if (ui->widgets[i]->kind != UI_LABEL && !ui->widgets[i]->hidden) {
                set_focus(ui, i);
                break;
            }
        }
        return act(UI_NOTHING, NULL, 0);
    }
    struct ui_widget *w = ui->focus >= 0 ? ui->widgets[ui->focus] : NULL;
    if (w == NULL) return (struct ui_action){ UI_KEY, NULL, 0, key };
    switch (w->kind) {
    case UI_BUTTON:
        if (key == '\n' || key == ' ') return act(UI_CLICKED, w, 0);
        break;
    case UI_TEXTBOX: {
        int n = (int)strlen(w->text);
        if (key == '\n') return act(UI_ENTERED, w, 0);
        if (key == '\b' && w->cursor > 0) {
            int from = (int)utf8_before(w->text, (size_t)w->cursor);
            memmove(w->text + from, w->text + w->cursor, (size_t)(n - w->cursor + 1));
            w->cursor = from;
        } else if (key == KEY_DELETE && w->cursor < n) {
            int to = (int)utf8_after(w->text, (size_t)w->cursor);
            memmove(w->text + w->cursor, w->text + to, (size_t)(n - to + 1));
        } else if (key == KEY_LEFT && w->cursor > 0) {
            w->cursor = (int)utf8_before(w->text, (size_t)w->cursor);
        } else if (key == KEY_RIGHT && w->cursor < n) {
            w->cursor = (int)utf8_after(w->text, (size_t)w->cursor);
        } else if (key == KEY_HOME) {
            w->cursor = 0;
        } else if (key == KEY_END) {
            w->cursor = n;
        } else if ((key >= 32 && key < 127) || key >= 0xA0) {
            char bytes[4];
            int count = utf8_put(bytes, key);
            if (n + count > UI_TEXT_MAX - 1) return act(UI_NOTHING, w, 0);
            memmove(w->text + w->cursor + count, w->text + w->cursor, (size_t)(n - w->cursor + 1));
            memcpy(w->text + w->cursor, bytes, (size_t)count);
            w->cursor += count;
        } else {
            return (struct ui_action){ UI_KEY, w, 0, key };
        }
        ui_redraw(ui, w);
        return act(UI_NOTHING, w, 0);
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
    case UI_LABEL:
        break;
    }
    return (struct ui_action){ UI_KEY, w, 0, key };
}

static struct ui_action mouse_for(struct ui *ui, int x, int y, int buttons) {
    bool down = (buttons & MOUSE_LEFT) && !(ui->last_buttons & MOUSE_LEFT);
    bool up = !(buttons & MOUSE_LEFT) && (ui->last_buttons & MOUSE_LEFT);
    ui->last_buttons = buttons;

    if (down && ui->menu_count > 0) {               /* the menu bar, and an open menu */
        if (ui->open_menu >= 0) {
            struct ui_menu *m = &ui->menus[ui->open_menu];
            int mx = menu_x(ui, ui->open_menu), line = (y - UI_MENU_BAR_H - 2) / UI_LINE_H;
            bool on_item = x >= mx && x < mx + MENU_W && y >= UI_MENU_BAR_H + 2 && line < m->count;
            ui->open_menu = -1;
            ui_draw(ui);
            if (on_item) return act(UI_MENU, NULL, m->ids[line]);
            if (y >= UI_MENU_BAR_H) return act(UI_NOTHING, NULL, 0);   /* a click that only closes it */
        }
        if (y < UI_MENU_BAR_H) {
            for (int i = 0; i < ui->menu_count; i++) {
                int mx = menu_x(ui, i), w = width_of(ui->menus[i].title) + 16;
                if (x >= mx && x < mx + w) {
                    ui->open_menu = i;
                    ui_draw(ui);
                }
            }
            return act(UI_NOTHING, NULL, 0);
        }
    }

    if (down) {
        for (int i = 0; i < ui->count; i++) {
            struct ui_widget *w = ui->widgets[i];
            if (!inside(w, x, y) || w->kind == UI_LABEL) continue;
            ui->held = i;
            set_focus(ui, i);
            if (w->kind == UI_BUTTON) {
                w->pressed = true;
                ui_redraw(ui, w);
            } else if (w->kind == UI_TEXTBOX) {
                char stars[UI_TEXT_MAX];
                size_t cursor;
                const char *shown = shown_text(w, stars, &cursor);
                size_t at = font_position(shown, x - w->x - 5 + text_slide(w, shown, cursor), theme()->text_size);
                w->cursor = 0;                      /* a star is one character of the text */
                if (!w->secret) w->cursor = (int)at;
                else while (at-- > 0) w->cursor = (int)utf8_after(w->text, (size_t)w->cursor);
                ui_redraw(ui, w);
            } else if (w->kind == UI_LIST) {
                int line = w->top + (y - w->y - 2) / UI_LINE_H;
                if (line < 0 || line >= w->count) return act(UI_NOTHING, w, 0);
                int64_t t = now_ms();
                bool twice = line == ui->last_click_line && t - ui->last_click_ms < DOUBLE_MS;
                ui->last_click_ms = t;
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
    if (up && ui->held >= 0) {
        struct ui_widget *w = ui->widgets[ui->held];
        ui->held = -1;
        if (w->kind == UI_BUTTON && w->pressed) {
            w->pressed = false;
            ui_redraw(ui, w);
            if (inside(w, x, y)) return act(UI_CLICKED, w, 0);   /* let go on it: pressed */
        }
    }
    return act(UI_NOTHING, NULL, 0);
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
                ui->open_menu = -1;
                ui_draw(ui);
                continue;
            }
            a = key_for(ui, e.key);
        } else if (e.type == EVENT_MOUSE) {
            a = mouse_for(ui, e.x, e.y, e.buttons);
        } else if (e.type == EVENT_RESIZE) {
            if (window_resize(ui->window, e.x, e.y) < 0) continue;
            uint32_t *pixels = window_map(ui->window, e.x, e.y);
            if (pixels == NULL) continue;
            window_unmap(ui->pixels, ui->width, ui->height);
            ui->pixels = pixels;
            ui->width = e.x;
            ui->height = e.y;
            ui->open_menu = -1;
            return act(UI_RESIZED, NULL, 0);        /* the program places, then ui_draw */
        } else if (e.type == EVENT_FOCUS) {
            continue;
        }
        if (a.kind != UI_NOTHING) return a;
    }
}
