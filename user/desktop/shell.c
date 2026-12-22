#include "desktop.h"
#include "sys/reboot.h"

/* The taskbar, the start menu, and starting programs. */

#define TASK_X     72               /* where the taskbar's buttons start */
#define TASK_W     132              /* one button, and the gap after it */
#define TASK_GAP   6
#define MAX_TASKS  MAX_CLIENTS
#define MENU_W     200              /* the start menu, and one of its lines */
#define MENU_ROW   26
#define MENU_PAD   4
#define NOTICE_US  6000000          /* how long a notice shows */

/* ---- Starting programs ----------------------------------------------------------------- */

static char notice[80];             /* what went wrong, on the top bar */
static int64_t notice_until;

static void show_notice(const char *what, const char *name) {
    snprintf(notice, sizeof(notice), "%s %s: %s", what, name, strerror(errno));
    fprintf(stderr, "desktop: %s\n", notice);
    notice_until = now_us() + NOTICE_US;
    damage_bar();
}

static void start_program(const char *path, const char *arguments) {
    struct spawn_request r = { path, arguments, { -1, -1, -1 }, 0 };
    if (spawn(&r) < 0) show_notice("Could not start", path);
}

int shell_tick(void) {
    int status;
    while (waitpid(-1, &status, WNOHANG) > 0) { }       /* programs we started, and that ended */
    if (notice[0] == '\0') return -1;
    int64_t left = notice_until - now_us();
    if (left > 0) return (int)(left / 1000) + 1;
    notice[0] = '\0';
    damage_bar();
    return -1;
}

/* ---- The taskbar: a button for each window, in the order they opened --------------------- */

static int tasks(struct window **out) {
    int n = 0;
    for (struct window *w = bottom; w && n < MAX_TASKS; w = w->next) {
        int i = n++;
        for (; i > 0 && out[i - 1]->id > w->id; i--) out[i] = out[i - 1];
        out[i] = w;
    }
    return n;
}

/* The buttons get narrower when there are too many for the bar. */
static struct rect task_button(int i, int count) {
    int step = TASK_W + TASK_GAP, room = screen.width - TASK_X;
    if (count * step > room) step = room / count;
    return (struct rect){ TASK_X + i * step, 4, step - TASK_GAP, TOP_BAR - 8 };
}

void damage_bar(void) {
    add_damage(0, 0, screen.width, TOP_BAR);
}

/* A button restores a minimised window, minimises the one with the keys,
   and brings any other to the front. */
void click_taskbar(int x, int y) {
    struct window *list[MAX_TASKS];
    int n = tasks(list);
    for (int i = 0; i < n; i++) {
        struct window *w = list[i];
        if (!rect_has(task_button(i, n), x, y)) continue;
        if (w == focus) {
            set_minimised(w, true);
        } else {
            set_minimised(w, false);
            raise_window(w);
        }
        return;
    }
}

/* ---- The start menu ------------------------------------------------------------------------ */

#define MENU_FILE "/etc/desktop.menu"
#define MAX_ITEMS 16

enum action { START, CLOCK, TEXT_CONSOLE, RESTART, SHUT_DOWN };

struct item {
    enum action action;
    bool new_group;                 /* a line is drawn above it */
    char label[24];
    char path[64], arguments[64];   /* START only */
};

/* Always there, and always last. */
static const struct item own_items[] = {
    { .action = START, .label = "Terminal", .path = "/bin/terminal", .new_group = true },
    { .action = CLOCK, .label = "Clock" },
    { .action = TEXT_CONSOLE, .label = "Text console", .new_group = true },
    { .action = RESTART, .label = "Restart" },
    { .action = SHUT_DOWN, .label = "Shut down" },
};
#define OWN_ITEMS ((int)(sizeof(own_items) / sizeof(own_items[0])))

static struct item items[MAX_ITEMS];
static int item_count;
static bool menu_open;
static int menu_at = -1;            /* the line under the pointer or the arrow keys; -1: none */
static bool menu_held;              /* a press the menu took: it keeps the mouse until let go */

static const struct rect menu_button = { 4, 4, TASK_X - TASK_GAP - 4, TOP_BAR - 8 };

/* `text` without the spaces around it. */
static char *trim(char *text) {
    while (*text && isspace((unsigned char)*text)) text++;
    size_t n = strlen(text);
    while (n > 0 && isspace((unsigned char)text[n - 1])) text[--n] = '\0';
    return text;
}

/* "Label = program arguments". A program with no '/' in its name is in
   /bin. False if the line is not an entry, or its program is not there. */
static bool parse_item(char *line, struct item *out) {
    char *equals = strchr(line, '=');
    if (line[0] == '#' || equals == NULL) return false;
    *equals = '\0';
    char *label = trim(line), *command = trim(equals + 1);
    char *arguments = command + strcspn(command, " \t");
    if (*arguments) *arguments++ = '\0';
    arguments = trim(arguments);
    if (*label == '\0' || *command == '\0') return false;
    *out = (struct item){ .action = START };
    if (snprintf(out->label, sizeof(out->label), "%s", label) >= (int)sizeof(out->label) ||
        snprintf(out->arguments, sizeof(out->arguments), "%s", arguments) >= (int)sizeof(out->arguments) ||
        snprintf(out->path, sizeof(out->path), "%s%s", strchr(command, '/') ? "" : "/bin/", command) >=
            (int)sizeof(out->path)) return false;
    return access(out->path, X_OK) == 0;
}

static void load_menu(void) {
    char line[256];
    FILE *f = fopen(MENU_FILE, "r");
    item_count = 0;
    while (f && item_count < MAX_ITEMS - OWN_ITEMS && fgets(line, sizeof(line), f)) {
        if (parse_item(line, &items[item_count])) item_count++;
    }
    if (f) fclose(f);
    memcpy(&items[item_count], own_items, sizeof(own_items));
    if (item_count == 0) items[0].new_group = false;    /* nothing above it to part from */
    item_count += OWN_ITEMS;
}

static struct rect menu_rect(void) {
    return (struct rect){ menu_button.x, TOP_BAR, MENU_W, item_count * MENU_ROW + 2 * MENU_PAD };
}

static struct rect menu_line(int i) {
    struct rect m = menu_rect();
    return (struct rect){ m.x + MENU_PAD, m.y + MENU_PAD + i * MENU_ROW, m.w - 2 * MENU_PAD, MENU_ROW };
}

bool menu_is_open(void) {
    return menu_open;
}

static void show_menu(bool open) {
    if (menu_open == open) return;
    menu_open = open;
    menu_at = -1;
    damage_rect(menu_rect());
    damage_bar();                               /* its button changes colour */
}

static void select_line(int i) {
    if (i == menu_at) return;
    menu_at = i;
    damage_rect(menu_rect());
}

static void choose(int i) {
    show_menu(false);
    const struct item *item = &items[i];
    struct window *clock;
    switch (item->action) {
    case START:
        start_program(item->path, item->arguments);
        break;
    case CLOCK:
        clock = window_with_title("Clock");
        if (clock) {
            set_minimised(clock, false);
            raise_window(clock);
        } else {
            start_program("/bin/clock", "");
        }
        break;
    case TEXT_CONSOLE:
        desktop_quit();
        break;
    case RESTART:
    case SHUT_DOWN:
        reboot(item->action == RESTART ? RB_AUTOBOOT : RB_POWER_OFF);
        show_notice("Failed:", item->label);    /* we are still here */
        break;
    }
}

void menu_key(int key) {
    if (key == KEY_MENU) show_menu(!menu_open);
    else if (key == 27) show_menu(false);       /* Esc */
    else if (key == KEY_DOWN) select_line((menu_at + 1) % item_count);
    else if (key == KEY_UP) select_line(menu_at <= 0 ? item_count - 1 : menu_at - 1);
    else if (key == '\n' && menu_at >= 0) choose(menu_at);
}

bool menu_mouse(int x, int y, int buttons, bool pressed, bool busy) {
    if (menu_held) {
        if (buttons == 0) menu_held = false;
        return true;
    }
    if (busy) return false;
    if (pressed && rect_has(menu_button, x, y) && window_at(x, y) == NULL) {
        show_menu(!menu_open);
        menu_held = true;
        return true;
    }
    if (!menu_open) return false;
    if (rect_has(menu_rect(), x, y)) {
        int line = -1;
        for (int i = 0; i < item_count; i++) if (rect_has(menu_line(i), x, y)) line = i;
        select_line(line);
        if (pressed && line >= 0) {
            menu_held = true;
            choose(line);
        }
        return true;
    }
    if (pressed) show_menu(false);              /* a click elsewhere closes it, */
    return false;                               /* and does what it always does */
}

/* ---- Drawing them ---------------------------------------------------------------------------- */

void draw_menu(struct canvas *on, int ox, int oy, struct rect r) {
    struct rect m = menu_rect();
    if (!menu_open || !rect_overlaps(m, r)) return;
    canvas_fill(on, m.x - ox, m.y - oy, m.w, m.h, RGB(71, 85, 105));
    canvas_fill(on, m.x - ox + 1, m.y - oy + 1, m.w - 2, m.h - 2, RGB(15, 23, 42));
    for (int i = 0; i < item_count; i++) {
        struct rect l = menu_line(i);
        if (i == menu_at) canvas_fill(on, l.x - ox, l.y - oy, l.w, l.h, RGB(37, 99, 235));
        if (items[i].new_group) canvas_fill(on, l.x - ox, l.y - oy, l.w, 1, RGB(71, 85, 105));
        canvas_text(on, l.x - ox + 10, l.y - oy + (MENU_ROW - CANVAS_TEXT_H) / 2, items[i].label,
                    RGB(255, 255, 255), 1);
    }
}

void draw_shell(struct canvas *on, int ox, int oy, bool bar) {
    if (!bar) return;
    struct window *list[MAX_TASKS];
    int n = tasks(list);
    /* Behind the buttons, at the right: what went wrong, or some help. */
    const char *text = notice[0] ? notice
                     : "Menu: inos or Windows key   Drag: title bar   Resize: corner   _: minimise";
    canvas_text(on, screen.width - canvas_text_width(text, 1) - 12 - ox, 6 - oy, text,
                notice[0] ? RGB(252, 165, 165) : RGB(200, 200, 200), 1);
    struct rect m = menu_button;
    canvas_fill(on, m.x - ox, m.y - oy, m.w, m.h, menu_open ? RGB(37, 99, 235) : RGB(51, 65, 85));
    canvas_text(on, m.x - ox + (m.w - canvas_text_width("inos", 1)) / 2, m.y - oy + 2, "inos",
                RGB(255, 255, 255), 1);
    for (int i = 0; i < n; i++) {
        struct rect b = task_button(i, n);
        canvas_fill(on, b.x - ox, b.y - oy, b.w, b.h, list[i] == focus ? RGB(37, 99, 235)
                    : list[i]->minimised ? RGB(30, 41, 59) : RGB(71, 85, 105));
        char label[sizeof(list[i]->title)];
        int fit = (b.w - 12) / CANVAS_TEXT_W;
        snprintf(label, sizeof(label), "%.*s", fit < 0 ? 0 : fit, list[i]->title);
        canvas_text(on, b.x - ox + 6, b.y - oy + 2, label,
                    list[i]->minimised ? RGB(148, 163, 184) : RGB(255, 255, 255), 1);
    }
}

/* The windows people find on a new desktop. */
void shell_start(bool terminal) {
    load_menu();
    start_program("/bin/picture", "-b 1030 170 /pictures/badge.bmp");
    start_program("/bin/clock", "-b");
    if (terminal) start_program("/bin/terminal", "");
}
