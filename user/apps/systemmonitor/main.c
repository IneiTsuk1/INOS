/* System Monitor: what runs, and how busy the machine is. The pages are at the left,
   as in the Task Manager of Windows 11; a search is above them, and what can be done
   with the chosen one beside the page's title. This file has the window. The tables are
   filled in lists.c, and performance.c has the graphs. */
#include "monitor.h"
#include "canvas.h"
#include "dialog.h"
#include "settings.h"
#include "theme.h"

#define W         900
#define H         600
#define TOP_H     44                    /* the button for the list of pages, and the search */
#define SIDE_W    172
#define SIDE_SMALL 44                   /* only the icons: */
#define NARROW    760                   /*   also in a window that is less wide, such as half the screen */
#define PAD       14
#define HEAD_H    52                    /* a page's title, and its buttons */
#define CARDS_W   224                   /* at the left of the page Performance */
#define LOOK_MS   1000
#define DOUBLE_MS 400
#define CTRL(c)   ((c) & 0x1F)
#define ESCAPE    27

struct machine machine;

static struct ui ui;
static enum page page = PROCESSES;
static struct table table = { .chosen = TABLE_NONE };
static bool small, wants_small;         /* the list of pages is only icons; and in a wide window */

static const char *const titles[PAGES] = { "Processes", "Performance", "Users", "Details", "Services", "Messages" };
static const char *const no_titles[PAGES] = { "", "", "", "", "", "" };
static const char *const page_icons[PAGES] = { "nav-processes", "nav-performance", "nav-users", "nav-details", "nav-services", "nav-messages" };

enum { END = 1, END_NOW, OPEN_LOG, DETAILS_OF };
static const struct ui_menu task_menu = { .title = "", .items = { "End task", "End at once...", "What it said", "Go to details" }, .ids = { END, END_NOW, OPEN_LOG, DETAILS_OF }, .count = 4 };
static const struct ui_menu others_menu = { .title = "", .items = { "What it said", "Go to details" }, .ids = { OPEN_LOG, DETAILS_OF }, .count = 2 };   /* one that we may not end */
static const struct ui_menu task_menu_there = { .title = "", .items = { "End task", "End at once...", "What it said" }, .ids = { END, END_NOW, OPEN_LOG }, .count = 3 };     /* on the page Details */
static const struct ui_menu others_menu_there = { .title = "", .items = { "What it said" }, .ids = { OPEN_LOG }, .count = 1 };
static const struct ui_menu message_menu = { .title = "", .items = { "All that it said" }, .ids = { OPEN_LOG }, .count = 1 };

static void draw_heads(struct canvas *c, const struct ui_widget *w);
static void draw_rows(struct canvas *c, const struct ui_widget *w);
static struct ui_widget side = UI_ICONS_INIT(UI_VIEW_SIDE), menu = UI_ICON_BUTTON_INIT("nav-menu", "Pages");
static struct ui_widget search = { .kind = UI_TEXTBOX, .label = "Type a name, user or PID to search" };
static struct ui_widget pane = UI_CARD_INIT(NULL, "", NULL), heading = { .kind = UI_LABEL, .size = 19 };
static struct ui_widget heads = UI_DRAWING_INIT(draw_heads), rows = UI_DRAWING_INIT(draw_rows);
static struct ui_widget cards = UI_DRAWING_INIT(performance_draw_list), graphs = UI_DRAWING_INIT(performance_draw);
static struct ui_widget button = UI_BUTTON_INIT("End task");

static void draw_heads(struct canvas *c, const struct ui_widget *w) {
    (void)w;
    table_draw_heads(c, &table);
}

static void draw_rows(struct canvas *c, const struct ui_widget *w) {
    table_draw_rows(c, w, &table, ui.focus >= 0 && ui.widgets[ui.focus] == w);
}

static bool may_end(const struct task *t) {
    return t && !t->kernel && (geteuid() == 0 || t->uid == geteuid());
}

/* ---- The window ----------------------------------------------------------------------------- */

static void place(void) {
    int left = small ? SIDE_SMALL : SIDE_W, x = left + PAD, y = TOP_H + HEAD_H, wide = ui.width - x - PAD;
    int high = ui.height - y - 6, find = ui.width - 2 * SIDE_W < 380 ? ui.width - 2 * SIDE_W : 380;
    bool tables = page != PERFORMANCE, totals = page == PROCESSES || page == USERS;
    ui_place(&menu, 7, 8, 30, 28);
    ui_place(&search, (ui.width - find) / 2, 8, find, 28);
    ui_place(&side, 0, TOP_H - 4, left, ui.height - TOP_H);
    ui_place(&pane, left, TOP_H, ui.width - left, ui.height - TOP_H);
    ui_place(&heading, x, TOP_H + 10, wide - 150, 32);
    ui_place(&button, ui.width - PAD - 124, TOP_H + 12, 124, 28);
    int heads_h = totals ? TABLE_TOTALS_H : TABLE_HEAD_H;
    ui_place(&heads, x, y, wide, heads_h);
    ui_place(&rows, x, y + heads_h, wide, high - heads_h);
    ui_place(&cards, x - 4, y, CARDS_W, high);
    ui_place(&graphs, x + CARDS_W + 12, y, wide - CARDS_W - 12, high);
    heads.hidden = rows.hidden = !tables;
    cards.hidden = graphs.hidden = tables;
}

/* What the button beside the title does now. */
static void set_button(void) {
    button.hidden = page == SERVICES || (page == PERFORMANCE && !performance_can_split());
    button.label = page == PERFORMANCE ? performance_is_split() ? "One graph" : "Each processor" : page == MESSAGES ? "Open log" : "End task";
    button.disabled = page != PERFORMANCE && page != MESSAGES && !may_end(lists_task(&table));
}

/* Show what there is, as it was at the last look. */
static void refill(void) {
    if (page == PERFORMANCE) {
        performance_look();
        cards.max = performance_list_height();
        table_scroll(&cards, 0);
    } else {
        lists_fill(&table, page, ui_text(&search));
        table_fit(&rows, &table);
    }
    set_button();
}

static void look(void) {
    while (waitpid(-1, NULL, WNOHANG) > 0) { }      /* a Log Viewer that was closed */
    if (machine_look(&machine)) performance_remember();
    refill();
}

/* The table or the cards have the keys, if a drawing had them: one that only shows
   something, or is on another page. */
static void focus_page(void) {
    const struct ui_widget *w = ui.focus >= 0 ? ui.widgets[ui.focus] : &rows;
    if (w == &rows || w == &heads || w == &cards || w == &graphs) ui_focus(&ui, page == PERFORMANCE ? &cards : &rows);
}

static void show_page(enum page to) {
    if (to != page) {
        page = to;
        table.chosen = TABLE_NONE;
        rows.top = 0;
        names_read();
    }
    ui_choose(&side, (int)page);
    heading.label = titles[page];
    if (page != PERFORMANCE) lists_columns(&table, page);
    place();
    refill();
    focus_page();
    ui_draw(&ui);
}

static void show_side(bool is_small) {
    small = is_small;
    ui_icons_set(&side, small ? no_titles : titles, page_icons, NULL, NULL, PAGES);
    ui_choose(&side, (int)page);
    place();
}

/* ---- What can be done ------------------------------------------------------------------------ */

static void end_chosen(bool at_once) {
    const struct task *t = lists_task(&table);
    char text[200];
    if (!may_end(t)) return;
    int id = t->id;                             /* the list goes on while we ask */
    snprintf(text, sizeof(text), at_once ? "End \"%s\" at once? It cannot save anything first." : "End \"%s\"? What is not saved in it may be lost.", t->name);
    if (!dialog_confirm(&ui, "End a program", text, "End")) return;
    if (kill(id, at_once ? SIGKILL : SIGTERM) < 0 && errno != ESRCH) dialog_message(&ui, "Not ended", strerror(errno));
    usleep(100000);
    look();
}

static void do_it(int id) {
    const struct task *t = lists_task(&table);
    if (id == END || id == END_NOW) end_chosen(id == END_NOW);
    else if (id == OPEN_LOG) open_log(page == MESSAGES ? lists_speaker(&table) : t ? t->id : 0);
    else if (id == DETAILS_OF && t) {
        int64_t key = t->id;
        ui_text_set(&search, "");
        show_page(DETAILS);
        for (int i = 0; i < table.count; i++) if (table.rows[i].key == key) table_choose(&rows, &table, i);
        set_button();
    }
    ui_draw(&ui);
}

static void press_button(void) {
    if (page == PERFORMANCE) {
        performance_split(!performance_is_split());
        set_button();
        ui_draw(&ui);
    } else if (page == MESSAGES) {
        open_log(0);
    } else {
        do_it(END);
    }
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Enter, or a double click. */
static void open_row(void) {
    const struct table_row *r = table_chosen(&table);
    if (r && r->opens) {
        lists_toggle(r->key);
        refill();
    } else if (r && page == MESSAGES) {
        do_it(OPEN_LOG);
    }
}

static void click_row(int x, int y) {
    static int64_t last_ms, last_key = TABLE_NONE;
    int64_t now = now_ms();
    int i = table_row_at(&rows, &table, y);
    table_choose(&rows, &table, i);
    const struct table_row *r = table_chosen(&table);
    bool twice = r && r->key == last_key && now - last_ms < DOUBLE_MS;
    bool on_arrow = r && r->opens && (r->group || x < 34);
    last_ms = now;
    last_key = r && !twice ? r->key : TABLE_NONE;       /* a third click starts again */
    if (on_arrow || twice) open_row();
    set_button();
    ui_draw(&ui);
}

static void context(void) {
    const struct task *t = lists_task(&table);
    set_button();
    ui_draw(&ui);
    if (page == MESSAGES && lists_speaker(&table) >= 0) ui_popup(&ui, &message_menu);
    else if (may_end(t)) ui_popup(&ui, page == DETAILS ? &task_menu_there : &task_menu);
    else if (t && !t->kernel) ui_popup(&ui, page == DETAILS ? &others_menu_there : &others_menu);
}

/* False: it closes. */
static bool take_key(const struct ui_action *a) {
    int key = a->key;
    if (key == CTRL('Q')) return false;
    if (key == '\t' && (a->modifiers & INPUT_CTRL)) {
        show_page((enum page)(((int)page + (a->modifiers & INPUT_SHIFT ? PAGES - 1 : 1)) % PAGES));
    } else if (key == CTRL('F')) {
        ui_focus(&ui, &search);
    } else if (key == ESCAPE && ui_text(&search)[0]) {
        ui_text_set(&search, "");
        refill();
        ui_draw(&ui);
    } else if (a->widget == &cards && performance_key(key)) {
        int top = performance_chosen_top();
        if (top < cards.top) table_scroll(&cards, top - cards.top);
        if (top + PERFORMANCE_CARD_H > cards.top + cards.h) table_scroll(&cards, top + PERFORMANCE_CARD_H - cards.top - cards.h);
        set_button();
        ui_draw(&ui);
    } else if (a->widget == &rows) {
        const struct table_row *r = table_chosen(&table);
        bool opens = r && r->opens && ((key == KEY_LEFT && r->open) || (key == KEY_RIGHT && !r->open));
        if (key == KEY_DELETE) do_it(END);
        else if (key == '\n' || opens) open_row();
        else if (!table_key(&rows, &table, key, a->modifiers)) return true;
        set_button();
        ui_draw(&ui);
    }
    return true;
}

static bool act_on(const struct ui_action *a) {
    if (a->kind == UI_CLOSED) return false;
    if (a->kind == UI_KEY) return take_key(a);
    if (a->kind == UI_MENU) do_it(a->id);
    if (a->kind == UI_RESIZED) {
        static bool narrow;
        if (narrow != (ui.width < NARROW)) {
            narrow = !narrow;
            show_side(narrow || wants_small);
        }
        place();
        refill();
        ui_draw(&ui);
    }
    if (a->kind == UI_SELECTED && a->widget == &side && a->id >= 0) show_page((enum page)a->id);
    if (a->kind == UI_CHANGED && a->widget == &search) {
        rows.top = 0;
        if (page == PERFORMANCE) show_page(PROCESSES);          /* there is nothing to find on it */
        refill();
        ui_draw(&ui);
    }
    if (a->kind == UI_CLICKED && a->widget == &button) press_button();
    if (a->kind == UI_CLICKED && a->widget == &menu) {
        show_side(!small);
        if (ui.width >= NARROW) {
            wants_small = small;
            app_setting_set("pages", small ? "icons" : "names");
        }
        refill();
        ui_draw(&ui);
    }
    if (a->kind == UI_CLICKED && a->widget == &heads) {
        lists_sort(&table, page, table_column_at(&heads, &table, a->x));
        refill();
        focus_page();
        ui_draw(&ui);
    }
    if (a->kind == UI_CLICKED && a->widget == &rows) click_row(a->x, a->y);
    if (a->kind == UI_CLICKED && a->widget == &cards) {
        performance_click(a->y + cards.top);
        set_button();
        ui_draw(&ui);
    }
    if (a->kind == UI_WHEEL && (a->widget == &rows || a->widget == &cards)) {
        table_scroll(a->widget, a->id * 3 * TABLE_ROW_H);
        ui_redraw(&ui, a->widget);
    }
    if (a->kind == UI_CONTEXT && a->widget == &rows) {
        table_choose(&rows, &table, table_row_at(&rows, &table, a->y));
        context();
    }
    return true;
}

int main(void) {
    char saved[8];
    if (ui_open(&ui, "System Monitor", W, H, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "systemmonitor: no desktop\n");
        return 1;
    }
    struct ui_widget *all[] = { &pane, &rows, &heads, &menu, &search, &side, &heading, &button, &cards, &graphs };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) ui_add(&ui, all[i]);
    names_read();
    wants_small = app_setting_get("pages", saved, sizeof(saved)) && strcmp(saved, "icons") == 0;
    show_side(wants_small);
    look();
    show_page(PROCESSES);
    int64_t next = now_ms() + LOOK_MS;
    for (bool on = true; on; ) {
        int64_t left = next - now_ms();
        struct ui_action a = ui_wait(&ui, left > 0 ? (uint64_t)left : 0);
        on = act_on(&a);
        if (now_ms() >= next) {
            next = now_ms() + LOOK_MS;
            if (on && ui.held < 0 && ui.open_menu < 0) {      /* nothing moves under the pointer's button */
                look();
                ui_draw(&ui);
            }
        }
    }
    ui_close(&ui);
    return 0;
}
