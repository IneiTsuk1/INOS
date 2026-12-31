/* Log Viewer: the system log in a window (docs/logging.md).
       logviewer [NUMBER | PROGRAM]     only what that process or program said */
#include "viewer.h"
#include "canvas.h"
#include "dialog.h"
#include "font.h"
#include "theme.h"
#include "ui.h"

#define PAD      10
#define BAR_H    28                     /* the search box and the drop-downs */
#define HEAD_H   22
#define ROW_H    21
#define DETAIL_H 62                     /* the chosen message, all of it */
#define LOW_H    30
#define LOOK_MS  500
#define COPY_MAX (1 << 20)              /* what the clipboard takes */
#define CTRL(c)  ((c) & 0x1F)
#define AMBER    RGB(224, 156, 52)
#define ROSE     RGB(217, 83, 101)

enum { COPY = 1, COPY_ALL, NEWEST, QUIT };

static struct ui ui;
static struct ui_menu menus[] = {
    { .title = "Log", .items = { "Copy the message", "Copy all that is shown", "Go to the newest", "Quit" }, .ids = { COPY, COPY_ALL, NEWEST, QUIT }, .count = 4 },
};
static const struct ui_menu line_menu = { .title = "", .items = { "Copy the message", "Copy all that is shown" }, .ids = { COPY, COPY_ALL }, .count = 2 };

static void draw_list(struct canvas *c, const struct ui_widget *w);
static void draw_head(struct canvas *c, const struct ui_widget *w);
static const char *const levels[] = { "Everything", "Info and up", "Warnings, errors", "Errors only" };    /* LOG_DEBUG and on */
static const char *const sources[] = { "All sources", "The kernel", "Services", "Programs" };   /* enum whose */
static const char *const times[] = { "This start", "Earlier too" };
static struct ui_widget find = UI_TEXTBOX_INIT, find_name = UI_LABEL_INIT("Find");
static struct ui_widget level = UI_CHOICE_INIT(levels, 4), source = UI_CHOICE_INIT(sources, 4), period = UI_CHOICE_INIT(times, 2);
static struct ui_widget list = UI_DRAWING_INIT(draw_list), head = UI_DRAWING_INIT(draw_head);
static struct ui_widget detail = UI_LABEL_INIT(""), status = UI_LABEL_INIT(""), all = UI_BUTTON_INIT("Show all");

static struct filter filter = { .level = LOG_INFO, .text = "", .pid = -1 };
static int chosen = -1;                 /* a line of the list */
static char said[160], whole[LOG_LINE_MAX + 80];

/* ---- The list ------------------------------------------------------------------------------- */

static int time_width(void) {
    return font_width(period.selected ? "00-00 00:00:00" : "00:00:00", theme()->text_size) + 14;
}

/* Where the columns start: time, program, message. */
static void columns(int at[3]) {
    at[0] = 26;
    at[1] = at[0] + time_width();
    at[2] = at[1] + 124;
}

static void draw_head(struct canvas *c, const struct ui_widget *w) {
    static const char *const names[] = { "Time", "From", "Message" };
    int at[3];
    (void)w;
    columns(at);
    canvas_fill(c, 0, 0, c->width, c->height, theme()->face);
    for (int i = 0; i < 3; i++) font_draw(c, at[i], 3, names[i], theme()->dim, theme()->text_size);
}

static uint32_t level_colour(int of) {
    return of == LOG_ERROR ? ROSE : of == LOG_WARNING ? AMBER : of == LOG_INFO ? theme()->accent : theme()->edge;
}

static void draw_list(struct canvas *c, const struct ui_widget *w) {
    const struct theme *th = theme();
    int at[3], size = th->text_size, right = c->width - (w->max > w->h ? 16 : 6);
    columns(at);
    canvas_round(c, 0, 0, c->width, c->height, 8, th->button, 255);
    canvas_round(c, 1, 1, c->width - 2, c->height - 2, 7, th->field, 255);
    struct canvas in = canvas_part(c, 2, 4, c->width - 4, c->height - 8);       /* half a line does not cover the edge */
    if (messages_shown == 0) font_draw(c, 26, 14, "Nothing like that has been said.", th->dim, size);
    for (int i = w->top / ROW_H; i < messages_shown && i * ROW_H < w->top + w->h; i++) {
        const struct message *m = messages_at(i);
        char when[24], from[40];
        int y = i * ROW_H - w->top, text_y = y + (ROW_H - font_height(size)) / 2;
        uint32_t ink = i == chosen ? th->accent_ink : th->ink, dim = i == chosen ? th->accent_ink : th->dim;
        if (i == chosen) canvas_round(&in, 2, y, right - 6, ROW_H, 5, th->accent, 255);
        else if (m->level >= LOG_WARNING) canvas_round(&in, 2, y, right - 6, ROW_H, 5, level_colour(m->level), 34);
        canvas_round(&in, 9, y + ROW_H / 2 - 4, 8, 8, 4, i == chosen && m->level == LOG_INFO ? th->accent_ink : level_colour(m->level), 255);
        message_time(m, when, sizeof(when));
        font_draw(&in, at[0] - 2, text_y, when, dim, size);
        if (m->pid == 0 && m->topic[0]) snprintf(from, sizeof(from), "%s", m->topic);
        else snprintf(from, sizeof(from), "%s", m->program);
        font_draw_in(&in, at[1] - 2, text_y, 116, from, ink, size);
        font_draw_in(&in, at[2] - 2, text_y, right - at[2] - 4, m->text, ink, size);
    }
}

static int furthest(void) {
    return list.max > list.h ? list.max - list.h : 0;
}

/* Is the newest message in sight? Then the list goes on with those that come. */
static bool at_end(void) {
    return list.top >= furthest() - ROW_H / 2;
}

static void scroll_to(int top) {
    list.top = top < 0 ? 0 : top > furthest() ? furthest() : top;
}

static void say(void) {
    const struct message *m = messages_at(chosen);
    static const char *const kinds[] = { "", "the kernel", "a service", "a program" };
    char only[48] = "";
    if (m == NULL) {
        detail.label = "Choose a message to see all of it.";
    } else {
        char when[24], who[64], topic[32] = "";
        message_time(m, when, sizeof(when));
        if (m->pid == 0) snprintf(who, sizeof(who), "the kernel");
        else snprintf(who, sizeof(who), "%s, %s, process %d", m->program, kinds[message_whose(m)], m->pid);
        if (m->topic[0]) snprintf(topic, sizeof(topic), " about %s", m->topic);
        snprintf(whole, sizeof(whole), "%s, %s%s, %s: %s", when, who, topic, log_level_name(m->level), m->text);
        detail.label = whole;
    }
    if (filter.program[0]) snprintf(only, sizeof(only), "Only %s. ", filter.program);
    else if (filter.pid >= 0) snprintf(only, sizeof(only), "Only process %d. ", filter.pid);
    snprintf(said, sizeof(said), "%s%d message%s, %d warning%s, %d error%s", only, messages_shown, messages_shown == 1 ? "" : "s",
             messages_warnings, messages_warnings == 1 ? "" : "s", messages_errors, messages_errors == 1 ? "" : "s");
    status.label = said;
    all.hidden = only[0] == '\0';
}

static void choose(int i) {
    chosen = i < 0 ? 0 : i >= messages_shown ? messages_shown - 1 : i;          /* -1 if there are none */
    if (chosen >= 0 && chosen * ROW_H < list.top) scroll_to(chosen * ROW_H);
    if (chosen >= 0 && (chosen + 1) * ROW_H + 8 > list.top + list.h) scroll_to((chosen + 1) * ROW_H + 8 - list.h);
    say();
    ui_draw(&ui);
}

/* The filter changed: go to the newest. */
static void show_again(void) {
    filter.text = ui_text(&find);
    filter.level = level.selected;
    filter.whose = (enum whose)source.selected;
    messages_filter(&filter);
    chosen = -1;
    list.max = messages_shown * ROW_H + 8;
    scroll_to(furthest());
    say();
    ui_draw(&ui);
}

/* Something new was said. What is chosen stays so, and where one reads stays in sight. */
static void look(void) {
    bool follow = at_end();
    const struct message *was = messages_at(chosen);
    int64_t ms = was ? was->ms : 0;
    int before = messages_shown;
    if (messages_new() == 0 || (messages_shown == before && !was)) return;
    if (messages_shown < before) {              /* the oldest were dropped */
        chosen = -1;
        for (int i = 0; was && i < messages_shown && chosen < 0; i++) if (messages_at(i)->ms == ms) chosen = i;
    }
    list.max = messages_shown * ROW_H + 8;
    scroll_to(follow ? furthest() : list.top);
    say();
    ui_redraw(&ui, &list);
    ui_redraw(&ui, &status);
}

/* ---- Copying ----------------------------------------------------------------------------------- */

static void copy(int from, int count) {
    char *text = malloc(COPY_MAX);
    size_t length = 0;
    if (text == NULL) return;
    for (int i = from; i < from + count && messages_at(i) && length + LOG_LINE_MAX < COPY_MAX; i++) {
        length += (size_t)message_line(messages_at(i), text + length, COPY_MAX - length);
    }
    if (length > 0 && clipboard_copy(ui.window, text, length) < 0) dialog_message(&ui, "Not copied", strerror(errno));
    free(text);
}

/* ---- The window ---------------------------------------------------------------------------------- */

static void place(void) {
    int y = UI_MENU_BAR_H + 8, right = ui.width - PAD, list_y = y + BAR_H + 6 + HEAD_H;
    bool end = at_end();
    ui_place(&find_name, PAD + 2, y + 2, 34, BAR_H);
    ui_place(&period, right - 108, y, 108, BAR_H);
    ui_place(&source, right - 108 - 8 - 116, y, 116, BAR_H);
    ui_place(&level, right - 108 - 8 - 116 - 8 - 140, y, 140, BAR_H);
    ui_place(&find, PAD + 38, y, level.x - 8 - PAD - 38, BAR_H);
    ui_place(&head, PAD, y + BAR_H + 6, ui.width - 2 * PAD, HEAD_H);
    ui_place(&list, PAD, list_y, ui.width - 2 * PAD, ui.height - list_y - DETAIL_H - LOW_H);
    ui_place(&detail, PAD + 4, ui.height - DETAIL_H - LOW_H + 5, ui.width - 2 * PAD - 8, DETAIL_H - 6);
    ui_place(&status, PAD + 4, ui.height - LOW_H, ui.width - 2 * PAD - 96, 24);
    ui_place(&all, right - 84, ui.height - LOW_H - 2, 84, 26);
    scroll_to(end ? furthest() : list.top);
}

/* False: it closes. */
static bool do_it(int id) {
    if (id == QUIT) return false;
    if (id == COPY && chosen >= 0) copy(chosen, 1);
    if (id == COPY_ALL) copy(0, messages_shown);
    if (id == NEWEST) choose(messages_shown - 1);
    return true;
}

static bool press_key(int key) {
    int page = list.h / ROW_H - 1, from = chosen < 0 ? messages_shown : chosen;
    if (key == KEY_UP) choose(from - 1);
    else if (key == KEY_DOWN) choose(chosen < 0 ? messages_shown - 1 : chosen + 1);
    else if (key == KEY_PAGE_UP) choose(from - page);
    else if (key == KEY_PAGE_DOWN) choose(from + page);
    else if (key == KEY_HOME) choose(0);
    else if (key == KEY_END) choose(messages_shown - 1);
    else if (key == CTRL('C')) return do_it(COPY);
    else if (key == CTRL('F')) {
        ui_focus(&ui, &find);
        ui_draw(&ui);
    } else if (key == CTRL('Q')) return false;
    return true;
}

int main(int argc, char **argv) {
    if (argc > 1 && isdigit((unsigned char)argv[1][0])) filter.pid = atoi(argv[1]);
    else if (argc > 1) snprintf(filter.program, sizeof(filter.program), "%s", argv[1]);
    if (ui_open(&ui, "Log Viewer", 760, 520, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "logviewer: no desktop\n");
        return 1;
    }
    if (!messages_load(false)) {
        dialog_message(&ui, "Log Viewer", "There is not enough memory.");
        return 1;
    }
    ui_menus(&ui, menus, 1);
    level.selected = LOG_INFO;
    struct ui_widget *widgets[] = { &list, &head, &find_name, &find, &level, &source, &period, &detail, &status, &all };
    for (size_t i = 0; i < sizeof(widgets) / sizeof(widgets[0]); i++) ui_add(&ui, widgets[i]);
    place();
    ui_focus(&ui, &list);
    show_again();
    for (bool on = true; on; ) {
        struct ui_action a = ui_wait(&ui, LOOK_MS);
        if (a.kind == UI_CLOSED) break;
        if (a.kind == UI_RESIZED) {
            place();
            ui_draw(&ui);
        }
        if (a.kind == UI_CHANGED && a.widget == &find) show_again();
        if (a.kind == UI_SELECTED && a.widget == &period) messages_load(period.selected == 1);
        if (a.kind == UI_SELECTED) show_again();
        if (a.kind == UI_CLICKED && a.widget == &all) {
            filter.pid = -1;
            filter.program[0] = '\0';
            show_again();
        }
        if ((a.kind == UI_CLICKED || a.kind == UI_CONTEXT) && a.widget == &list) {
            int line = (a.y - 4 + list.top) / ROW_H;
            if (line < messages_shown) choose(line);
            if (a.kind == UI_CONTEXT && chosen >= 0) ui_popup(&ui, &line_menu);
        }
        if (a.kind == UI_WHEEL) {
            scroll_to(list.top + a.id * 3 * ROW_H);
            ui_redraw(&ui, &list);
        }
        if (a.kind == UI_MENU) on = do_it(a.id);
        if (a.kind == UI_KEY) on = press_key(a.key);
        if (ui.held < 0 && ui.open_menu < 0) look();        /* nothing moves under the pointer's button */
    }
    ui_close(&ui);
    return 0;
}
