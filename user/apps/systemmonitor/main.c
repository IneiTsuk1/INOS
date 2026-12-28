/* System Monitor: the processors and the memory over the last minutes, and
   the programs that run, which can be ended here. */
#include "monitor.h"
#include "canvas.h"
#include "dialog.h"
#include "font.h"
#include "icon.h"
#include "pwd.h"
#include "theme.h"
#include "ui.h"

#define PAD      10
#define GRAPH_H  116
#define TABS_H   28                     /* what the list shows, and in which order */
#define HEAD_H   22
#define LOW_H    40
#define ROW_H    26                     /* of UI_ICONS as rows, */
#define NOTES_W  210                    /* and the columns at its right */
#define LOOK_MS  1000
#define SAMPLES  120
#define CTRL(c)  ((c) & 0x1F)

enum { PROGRAMS = 1, EVERYTHING, SERVICES, MEMORY, PROCESSORS, MESSAGES, BY_BUSY, BY_MEMORY, BY_NAME, END, END_NOW, OPEN_LOG, QUIT };

static struct ui ui;
static struct ui_menu menus[] = {
    { "Show", { "Programs", "Kernel threads too", "Services", "Memory", "Processors", "Messages", "Quit" },
      { PROGRAMS, EVERYTHING, SERVICES, MEMORY, PROCESSORS, MESSAGES, QUIT }, 7 },
    { "Sort", { "By processor", "By memory", "By name" }, { BY_BUSY, BY_MEMORY, BY_NAME }, 3 },
};
static const struct ui_menu task_menu = { "", { "End", "End at once...", "What it said" }, { END, END_NOW, OPEN_LOG }, 3 };
static const struct ui_menu others_menu = { "", { "What it said" }, { OPEN_LOG }, 1 };      /* one that we may not end */

static void draw_busy(struct canvas *c, const struct ui_widget *w);
static void draw_memory(struct canvas *c, const struct ui_widget *w);
static void draw_use(struct canvas *c, const struct ui_widget *w);
static struct ui_widget busy_graph = UI_DRAWING_INIT(draw_busy), memory_graph = UI_DRAWING_INIT(draw_memory);
static struct ui_widget use = UI_DRAWING_INIT(draw_use);        /* the page about memory */
static struct ui_widget list = UI_ICONS_INIT(UI_VIEW_ROWS), status = UI_LABEL_INIT(""), end = UI_BUTTON_INIT("End");
static const char *const views[] = { "Programs", "Everything", "Services", "Memory", "CPUs", "Messages" };   /* PROGRAMS and on */
static const char *const orders[] = { "By processor", "By memory", "By name" };         /* BY_BUSY and on */
static struct ui_widget tabs = UI_TABS_INIT(views, 6), sort = UI_CHOICE_INIT(orders, 3);
static struct ui_widget heads[4] = { UI_LABEL_INIT("Program"), UI_LABEL_INIT(""), UI_LABEL_INIT(""), UI_LABEL_INIT("") };

static struct machine machine;
static struct memory uses;
static struct service services[MOST_SERVICES];
static int show = PROGRAMS, order = BY_BUSY;
static float busy_past[SAMPLES], memory_past[SAMPLES];  /* 0 to 1, the newest last */
static int sampled;

static const struct task *rows[MOST_TASKS];             /* what the list shows */
static const char *names[MOST_TASKS], *icons[MOST_TASKS], *notes[MOST_TASKS];
static char note_text[MOST_TASKS][48], said[200];

/* ---- The graphs ---------------------------------------------------------------------------- */

void size_words(char *out, size_t size, unsigned long kb) {
    if (kb < 1000) snprintf(out, size, "%lu KB", kb);
    else if (kb < 100000) snprintf(out, size, "%.1f MB", (double)kb / 1024);
    else snprintf(out, size, "%lu MB", kb / 1024);
}

static void draw_graph(struct canvas *c, const char *title, const char *now, const float *past, uint32_t colour) {
    const struct theme *th = theme();
    int size = th->text_size, wide = font_width(now, size), high = c->height - 34, bottom = c->height - 6;
    canvas_round(c, 0, 0, c->width, c->height, 8, th->button, 255);
    canvas_round(c, 1, 1, c->width - 2, c->height - 2, 7, th->field, 255);
    font_draw_in(c, 10, 6, c->width - wide - 30, title, th->ink, size);
    font_draw(c, c->width - 10 - wide, 6, now, th->dim, size);
    for (int i = 0; i <= 2; i++) canvas_fill_alpha(c, 6, bottom - high * i / 2, c->width - 12, 1, th->edge, 90);
    int room = c->width - 12, before = -1;
    for (int x = 0; x < room; x++) {            /* the newest at the right */
        float at = (float)(SAMPLES - 1) * (float)x / (float)(room - 1);
        int i = (int)at, after = i + 1 < SAMPLES ? i + 1 : i;
        if (i < SAMPLES - sampled) continue;
        float value = past[i] + (past[after] - past[i]) * (at - (float)i);
        int y = bottom - (int)(value * (float)(high - 2)) - 1;
        int from = before < 0 || before > y ? y : before, to = before > y ? before : y;
        canvas_fill_alpha(c, 6 + x, y, 1, bottom - y, colour, 60);
        canvas_fill(c, 6 + x, from, 1, to - from + 2, colour);
        before = y;
    }
}

static void draw_busy(struct canvas *c, const struct ui_widget *w) {
    char title[40], now[24];
    (void)w;
    snprintf(title, sizeof(title), machine.cpus == 1 ? "Processor" : "%d processors", machine.cpus);
    snprintf(now, sizeof(now), "%.0f %%", machine.busy);
    draw_graph(c, title, now, busy_past, theme()->accent);
}

static void draw_memory(struct canvas *c, const struct ui_widget *w) {
    char used[24], all[24], now[60];
    (void)w;
    size_words(used, sizeof(used), machine.memory_kb - machine.free_kb);
    size_words(all, sizeof(all), machine.memory_kb);
    snprintf(now, sizeof(now), "%s of %s", used, all);
    draw_graph(c, "Memory", now, memory_past, RGB(136, 118, 217));
}

static void draw_use(struct canvas *c, const struct ui_widget *w) {
    (void)w;
    draw_memory_page(c, &uses);
}

static void remember(float *past, double value) {
    memmove(past, past + 1, (SAMPLES - 1) * sizeof(*past));
    past[SAMPLES - 1] = value < 0 ? 0 : value > 1 ? 1 : (float)value;
}

/* ---- The list --------------------------------------------------------------------------------- */

static int compare(const void *a, const void *b) {
    const struct task *x = *(const struct task *const *)a, *y = *(const struct task *const *)b;
    int tenths = (int)(y->busy * 10 + 0.5) - (int)(x->busy * 10 + 0.5);     /* as they are shown */
    if (order == BY_BUSY && tenths) return tenths;
    if (order == BY_BUSY && x->cpu_us != y->cpu_us) return x->cpu_us < y->cpu_us ? 1 : -1;
    if (order == BY_MEMORY && x->kb != y->kb) return x->kb < y->kb ? 1 : -1;
    int names_differ = order == BY_NAME ? strcasecmp(x->name, y->name) : 0;
    return names_differ ? names_differ : x->id - y->id;
}

static bool shows_tasks(void) {
    return show == PROGRAMS || show == EVERYTHING;
}

static const struct task *chosen(void) {
    return shows_tasks() && list.selected >= 0 && list.selected < list.count ? rows[list.selected] : NULL;
}

static const char *user_name(unsigned uid) {
    static char text[32];
    const struct passwd *who = getpwuid(uid);
    if (who) return who->pw_name;
    snprintf(text, sizeof(text), "user %u", uid);
    return text;
}

static bool may_end(const struct task *t) {
    return t && !t->kernel && (geteuid() == 0 || t->uid == geteuid());
}

static void say(void) {
    const struct task *t = chosen();
    int minutes = (int)(machine.up_s / 60), programs = 0;
    for (int i = 0; i < machine.task_count; i++) programs += !machine.tasks[i].kernel;
    if (show == MESSAGES) snprintf(said, sizeof(said), list.count == 0 ? "No warnings and no errors so far." :
                                   "The newest warnings and errors. The Log Viewer has the rest.");
    else if (show == MEMORY) snprintf(said, sizeof(said), "%d kernel stacks. The most that one ever used: %.1f of %lu KB", uses.stacks,
                                 (double)uses.stack_deepest / 1024, uses.stack_size / 1024);
    else if (t && t->kernel) snprintf(said, sizeof(said), "%s: a part of the kernel, %s", t->name, t->state);
    else if (t) snprintf(said, sizeof(said), "%s: %s's, %s, %d thread%s, %.1f s of work", t->name, user_name(t->uid), t->state,
                         t->threads, t->threads == 1 ? "" : "s", (double)t->cpu_us / 1e6);
    else if (minutes < 60) snprintf(said, sizeof(said), "%d programs. On for %d minute%s", programs, minutes, minutes == 1 ? "" : "s");
    else snprintf(said, sizeof(said), "%d programs. On for %d h %d min", programs, minutes / 60, minutes % 60);
    status.label = said;
    end.label = show == MESSAGES ? "Open log" : "End";
    end.disabled = show != MESSAGES && !may_end(t);
    end.hidden = show == MEMORY;
}

static void fill_services(void) {
    int count = look_at_services(services, MOST_SERVICES);
    for (int i = 0; i < count; i++) {
        names[i] = services[i].name;
        icons[i] = "program";
        snprintf(note_text[i], sizeof(note_text[i]), "%s\t%s", services[i].when, services[i].state);
        notes[i] = note_text[i];
    }
    list.count = count;
}

static void fill_processors(void) {
    static char titles[MOST_PROCESSORS][24];
    int count = machine.cpus < MOST_PROCESSORS ? machine.cpus : MOST_PROCESSORS;
    for (int i = 0; i < count; i++) {
        const struct processor *p = &machine.processors[i];
        snprintf(titles[i], sizeof(titles[i]), "Processor %d", i + 1);
        names[i] = titles[i];
        icons[i] = "systemmonitor";
        snprintf(note_text[i], sizeof(note_text[i]), "%.0f %%\t%d\t%.0f", p->busy, p->waiting, p->switches_s);
        notes[i] = note_text[i];
    }
    list.count = count;
}

static void fill_messages(void) {
    int count = look_at_messages();
    for (int i = 0; i < count; i++) {
        const struct trouble *t = trouble(i);
        names[i] = t->text;
        icons[i] = t->error ? "mark-bad" : "mark-warning";
        snprintf(note_text[i], sizeof(note_text[i]), "%s\t%s", t->from, t->when);
        notes[i] = note_text[i];
    }
    list.count = count;
}

static void fill_tasks(void) {
    int count = 0;
    for (int i = 0; i < machine.task_count; i++) {
        if (!machine.tasks[i].kernel || show == EVERYTHING) rows[count++] = &machine.tasks[i];
    }
    qsort(rows, (size_t)count, sizeof(rows[0]), compare);
    for (int i = 0; i < count; i++) {
        char memory_words[20] = "";
        if (!rows[i]->kernel) size_words(memory_words, sizeof(memory_words), rows[i]->kb);
        names[i] = rows[i]->name;
        icons[i] = icon_known(rows[i]->name) ? rows[i]->name : "program";
        snprintf(note_text[i], sizeof(note_text[i]), "%.1f %%\t%s\t%d", rows[i]->busy, memory_words, rows[i]->id);
        notes[i] = note_text[i];
    }
    list.count = count;
}

/* Above the columns of the list, which make room for its scroll bar. */
static void place_heads(void) {
    int columns = show == SERVICES || show == MESSAGES ? 2 : 3, bar = list.count > (list.h - 8) / ROW_H ? 12 : 0;
    int x = ui.width - PAD - 4 - bar - NOTES_W, y = list.y - HEAD_H;
    heads[0].hidden = show == MEMORY;
    ui_place(&heads[0], PAD + 12, y, 150, HEAD_H);
    for (int i = 1; i < 4; i++) {
        heads[i].hidden = i > columns || show == MEMORY;
        ui_place(&heads[i], x + (i - 1) * NOTES_W / columns, y, NOTES_W / columns, HEAD_H);
    }
}

/* Fill the list again. The same program stays chosen, wherever it is now. */
static void refresh(void) {
    static const char *const task_words[4] = { "Program", "CPU", "Memory", "Number" };
    static const char *const service_words[4] = { "Service", "Starts", "State", "" };
    static const char *const processor_words[4] = { "Processor", "Busy", "Waiting", "Switches/s" };
    static const char *const message_words[4] = { "Message", "From", "Time", "" };
    const char *const *words = show == SERVICES ? service_words : show == MESSAGES ? message_words : show == PROCESSORS ? processor_words : task_words;
    const struct task *was = chosen();
    int id = was ? was->id : -1, line = list.selected, shown = (list.h - 8) / ROW_H;
    while (waitpid(-1, NULL, WNOHANG) > 0) { }  /* a Log Viewer that was closed */
    if (machine_look(&machine)) {
        if (sampled < SAMPLES) sampled++;
        remember(busy_past, machine.busy / 100);
        remember(memory_past, machine.memory_kb ? 1 - (double)machine.free_kb / (double)machine.memory_kb : 0);
    }
    if (show == SERVICES) fill_services();
    else if (show == PROCESSORS) fill_processors();
    else if (show == MESSAGES) fill_messages();
    else if (show == MEMORY) look_at_memory(&uses);
    else fill_tasks();
    if (show == MEMORY) list.count = 0;
    list.hidden = show == MEMORY;
    use.hidden = show != MEMORY;
    list.items = names;
    list.icons = icons;
    list.notes = notes;
    if (shows_tasks()) line = -1;
    for (int i = 0; shows_tasks() && i < list.count; i++) if (rows[i]->id == id) line = i;
    list.selected = line < list.count ? line : -1;
    if (list.top > list.count - shown) list.top = list.count > shown ? list.count - shown : 0;
    for (int i = 0; i < 4; i++) heads[i].label = words[i];
    place_heads();
    say();
}

/* ---- Ending ---------------------------------------------------------------------------------- */

static void end_chosen(bool at_once) {
    const struct task *t = chosen();
    char text[200];
    if (!may_end(t)) return;
    int id = t->id;                             /* the list goes on while we ask */
    snprintf(text, sizeof(text), at_once ? "End \"%s\" at once? It cannot save anything first." : "End \"%s\"? What is not saved in it may be lost.", t->name);
    if (!dialog_confirm(&ui, "End a program", text, "End")) return;
    if (kill(id, at_once ? SIGKILL : SIGTERM) < 0 && errno != ESRCH) dialog_message(&ui, "Not ended", strerror(errno));
    usleep(100000);
}

/* ---- The window -------------------------------------------------------------------------------- */

static void place(void) {
    int top = UI_MENU_BAR_H + 6, wide = (ui.width - 3 * PAD) / 2, tabs_y = top + GRAPH_H + 8;
    int list_y = tabs_y + TABS_H + 6 + HEAD_H;
    ui_place(&busy_graph, PAD, top, wide, GRAPH_H);
    ui_place(&memory_graph, 2 * PAD + wide, top, ui.width - 3 * PAD - wide, GRAPH_H);
    ui_place(&tabs, PAD, tabs_y, ui.width - 3 * PAD - 130, TABS_H);
    ui_place(&sort, ui.width - PAD - 130, tabs_y, 130, TABS_H - 2);
    ui_place(&list, PAD, list_y, ui.width - 2 * PAD, ui.height - list_y - LOW_H);
    ui_place(&use, PAD, tabs_y + TABS_H + 8, ui.width - 2 * PAD, ui.height - tabs_y - TABS_H - 8 - LOW_H);
    ui_place(&status, PAD + 4, ui.height - LOW_H + 6, ui.width - 2 * PAD - (show == MEMORY ? 0 : 98), 28);
    ui_place(&end, ui.width - PAD - 80, ui.height - LOW_H + 6, 80, 28);
}

/* False: it closes. */
static bool do_it(int id) {
    if (id == QUIT) return false;
    if (id == END || id == END_NOW) end_chosen(id == END_NOW);
    if (id == OPEN_LOG) open_log(chosen() ? chosen()->id : 0);
    if (id >= BY_BUSY && id <= BY_NAME) order = id;
    if (id >= PROGRAMS && id <= MESSAGES && id != show) {
        show = id;
        list.selected = -1;
        list.top = 0;
        place();
    }
    ui_choose(&tabs, show - PROGRAMS);
    ui_choose(&sort, order - BY_BUSY);
    sort.disabled = !shows_tasks();             /* the others stay in their own order */
    refresh();
    ui_draw(&ui);
    return true;
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int main(void) {
    if (ui_open(&ui, "System Monitor", 740, 554, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "systemmonitor: no desktop\n");
        return 1;
    }
    ui_menus(&ui, menus, 2);
    struct ui_widget *all[] = { &list, &use, &busy_graph, &memory_graph, &tabs, &sort, &heads[0], &heads[1], &heads[2], &heads[3], &status, &end };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) ui_add(&ui, all[i]);
    place();
    refresh();
    ui_draw(&ui);
    int64_t next = now_ms() + LOOK_MS;
    for (bool on = true; on; ) {
        int64_t left = next - now_ms();
        struct ui_action a = ui_wait(&ui, left > 0 ? (uint64_t)left : 0);
        if (a.kind == UI_CLOSED) break;
        if (a.kind == UI_RESIZED) {
            place();
            place_heads();
            ui_draw(&ui);
        }
        if (a.kind == UI_SELECTED && a.widget == &tabs) do_it(PROGRAMS + a.id);
        if (a.kind == UI_SELECTED && a.widget == &sort) do_it(BY_BUSY + a.id);
        if (a.kind == UI_SELECTED && a.widget == &list) {
            say();
            ui_redraw(&ui, &status);
            ui_redraw(&ui, &end);
        }
        if (a.kind == UI_MENU) on = do_it(a.id);
        if (a.kind == UI_CLICKED && a.widget == &end) do_it(show == MESSAGES ? OPEN_LOG : END);
        if (a.kind == UI_OPENED && a.widget == &list && show == MESSAGES && trouble(a.id)) open_log(trouble(a.id)->pid);
        if (a.kind == UI_KEY && a.key == KEY_DELETE && show != MESSAGES) do_it(END);
        if (a.kind == UI_KEY && a.key == CTRL('Q')) on = false;
        if (a.kind == UI_CONTEXT && a.widget == &list) {
            say();
            if (may_end(chosen())) ui_popup(&ui, &task_menu);
            else if (chosen() && !chosen()->kernel) ui_popup(&ui, &others_menu);
            else ui_draw(&ui);
        }
        if (now_ms() >= next) {
            next = now_ms() + LOOK_MS;
            if (ui.held < 0 && ui.open_menu < 0) {      /* nothing moves under the pointer's button */
                refresh();
                ui_draw(&ui);
            }
        }
    }
    ui_close(&ui);
    return 0;
}
