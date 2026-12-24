#include "desktop.h"
#include "session.h"

/* The taskbar, the start menu, and starting programs. */

#define TASK_X     72               /* where the taskbar's buttons start */
#define TASK_W     132              /* one button, and the gap after it */
#define TASK_GAP   6
#define WORKSPACE_W 22
#define MAX_TASKS  MAX_CLIENTS
#define MENU_W     220              /* the start menu, and one of its lines */
#define MENU_ROW   28
#define MENU_PAD   8
#define MENU_GAP   6                /* it floats this far below the bar */
#define STARTUP_FILE "/etc/startup"
#define NOTICE_US  6000000          /* how long a notice shows */

/* ---- Starting programs ----------------------------------------------------------------- */

static char notice[80];             /* what went wrong, on the top bar */
static int64_t notice_until;

static void show_notice(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(notice, sizeof(notice), format, arguments);
    va_end(arguments);
    fprintf(stderr, "desktop: %s\n", notice);
    notice_until = now_us() + NOTICE_US;
    damage_bar();
}

/* What we started, to say which one crashed. */
static struct { pid_t pid; char name[24]; } started[MAX_CLIENTS];

static void start_program(const char *path, const char *arguments) {
    struct spawn_request r = { path, arguments, { -1, -1, -1 }, 0 };
    const char *name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    pid_t pid = spawn(&r);
    if (pid < 0) {
        show_notice("Could not start %s: %s", name, strerror(errno));
        return;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (started[i].pid != 0) continue;
        started[i].pid = pid;
        snprintf(started[i].name, sizeof(started[i].name), "%s", name);
        return;
    }
}

static void program_ended(pid_t pid, int status) {
    int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    bool crash = sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE || sig == SIGABRT;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (started[i].pid != pid) continue;
        started[i].pid = 0;
        if (crash) show_notice("%s crashed: %s", started[i].name, strsignal(sig));
    }
}

int shell_tick(void) {
    int status;
    for (pid_t pid; (pid = waitpid(-1, &status, WNOHANG)) > 0; ) program_ended(pid, status);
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
        if (w->workspace != workspace) continue;
        if (w->owner) continue;                 /* a dialog: its owner's button stands for it */
        int i = n++;
        for (; i > 0 && out[i - 1]->id > w->id; i--) out[i] = out[i - 1];
        out[i] = w;
    }
    return n;
}

/* At the right: a small one for each workspace. */
static struct rect workspace_button(int i) {
    return (struct rect){ screen.width - 4 - (WORKSPACES - i) * WORKSPACE_W, 4, WORKSPACE_W - 3, TOP_BAR - 8 };
}

/* The buttons get narrower when there are too many for the bar. */
static struct rect task_button(int i, int count) {
    int step = TASK_W + TASK_GAP, room = workspace_button(0).x - TASK_X;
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
    for (int i = 0; i < WORKSPACES; i++) if (rect_has(workspace_button(i), x, y)) set_workspace(i);
    for (int i = 0; i < n; i++) {
        struct window *w = list[i];
        if (!rect_has(task_button(i, n), x, y)) continue;
        if (w == window_root(focus)) {
            set_minimised(w, true);
        } else {
            show_window(w);
        }
        return;
    }
}

void start_terminal(void) {
    start_program("/bin/terminal", "");
}

/* ---- The start menu ------------------------------------------------------------------------ */

#define MENU_FILE "/etc/desktop.menu"
#define MAX_ITEMS 16

enum action { START, CLOCK, TEXT_CONSOLE, LOG_OUT, RESTART, SHUT_DOWN };

struct item {
    enum action action;
    bool new_group;                 /* a line is drawn above it */
    char label[24];
    char path[64], arguments[64];   /* START only */
    const char *icon;               /* NULL: the program's own */
};

/* Always there, and always last. */
static const struct item own_items[] = {
    { .action = START, .label = "Terminal", .path = "/bin/terminal", .icon = "terminal", .new_group = true },
    { .action = CLOCK, .label = "Clock", .icon = "clock" },
    { .action = LOG_OUT, .label = "Log out", .icon = "logout", .new_group = true },
    { .action = RESTART, .label = "Restart", .icon = "restart" },
    { .action = SHUT_DOWN, .label = "Shut down", .icon = "power" },
    { .action = TEXT_CONSOLE, .label = "Text console", .icon = "terminal" },        /* root only */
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
    if (geteuid() != 0) item_count--;           /* it is a root shell */
}

static struct rect menu_rect(void) {
    return (struct rect){ menu_button.x + 2, TOP_BAR + MENU_GAP, MENU_W, item_count * MENU_ROW + 2 * MENU_PAD };
}

static struct rect menu_line(int i) {
    struct rect m = menu_rect();
    return (struct rect){ m.x + MENU_PAD, m.y + MENU_PAD + i * MENU_ROW, m.w - 2 * MENU_PAD, MENU_ROW };
}

bool menu_is_open(void) {
    return menu_open;
}

bool menu_glass(struct rect *r) {
    *r = menu_rect();
    return menu_open;
}

static void show_menu(bool open) {
    if (menu_open == open) return;
    menu_open = open;
    menu_at = -1;
    damage_rect(with_shadow(menu_rect()));
    damage_rect(menu_button);                   /* it changes colour */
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
            show_window(clock);
        } else {
            start_program("/bin/clock", "");
        }
        break;
    /* The session manager does these once every window is closed. */
    case LOG_OUT:      desktop_quit(SESSION_DONE); break;
    case RESTART:      desktop_quit(SESSION_RESTART); break;
    case SHUT_DOWN:    desktop_quit(SESSION_SHUT_DOWN); break;
    case TEXT_CONSOLE: desktop_quit(SESSION_TEXT_CONSOLE); break;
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
    if (!menu_open || !rect_overlaps(with_shadow(m), r)) return;
    const struct theme *th = theme();
    draw_shadow(on, m, ox, oy);
    if (!rect_overlaps(m, r)) return;           /* only its shadow is there */
    draw_glass(on, m, ox, oy, GLASS_RADIUS);
    draw_glass_edge(on, m, ox, oy, GLASS_RADIUS);
    for (int i = 0; i < item_count; i++) {
        struct rect l = menu_line(i);
        if (i == menu_at) canvas_round(on, l.x - ox, l.y - oy, l.w, l.h, 7, th->accent, 255);
        if (items[i].new_group) canvas_fill_alpha(on, l.x - ox + 4, l.y - oy, l.w - 8, 1, th->panel_edge, 70);
        const char *slash = strrchr(items[i].path, '/');
        draw_icon(on, l.x - ox + 7, l.y - oy + (MENU_ROW - 16) / 2, 16, items[i].icon ? items[i].icon
                  : slash ? slash + 1 : items[i].path);
        draw_text(on, l.x - ox + 32, l.y - oy, l.w - 40, MENU_ROW, items[i].label,
                  i == menu_at ? th->accent_ink : th->panel_ink);
    }
}

void draw_shell(struct canvas *on, int ox, int oy, bool bar) {
    if (!bar || login_screen) return;
    const struct theme *th = theme();
    struct window *list[MAX_TASKS];
    struct window *active = window_root(focus);
    int n = tasks(list);
    /* At the right: what went wrong, or some help if there is room. */
    const char *text = notice[0] ? notice
                     : "Alt+Tab: next window   Windows key: menu, with an arrow: arrange";
    int wide = text_width(text);
    struct rect first = workspace_button(0);
    int end = n ? task_button(n - 1, n).x + TASK_W : TASK_X;
    if (notice[0] || first.x - wide - 12 >= end) draw_text(on, first.x - wide - 12 - ox, -oy, wide, TOP_BAR, text, notice[0] ? th->alert : th->panel_dim);
    struct rect m = menu_button;
    canvas_round(on, m.x - ox, m.y - oy, m.w, m.h, 6, th->panel_edge, menu_open ? 80 : 30);
    if (menu_open) canvas_round(on, m.x - ox + 8, m.y - oy + m.h - 2, m.w - 16, 2, 1, th->accent, 255);
    draw_icon(on, m.x - ox + 5, m.y - oy + (m.h - 16) / 2, 16, "inos");
    draw_text(on, m.x - ox + 25, m.y - oy, m.w - 26, m.h, "INOS", th->panel_ink);
    for (int i = 0; i < n; i++) {
        struct rect b = task_button(i, n);
        /* The one with the keys is the brightest glass, with a line under it. */
        canvas_round(on, b.x - ox, b.y - oy, b.w, b.h, 6, th->panel_edge, list[i] == active ? 80
                     : list[i]->minimised ? 12 : 36);
        if (list[i] == active) canvas_round(on, b.x - ox + 8, b.y - oy + b.h - 2, b.w - 16, 2, 1, th->accent, 255);
        draw_icon(on, b.x - ox + 4, b.y - oy + (b.h - 16) / 2, 16, list[i]->icon);
        draw_text(on, b.x - ox + 24, b.y - oy, b.w - 28, b.h, list[i]->title,
                  list[i]->minimised ? th->panel_dim : th->panel_ink);
    }
    for (int i = 0; i < WORKSPACES; i++) {      /* brighter if there are windows on it */
        struct rect b = workspace_button(i);
        char number[2] = { (char)('1' + i), '\0' };
        bool used = false;
        for (struct window *w = bottom; w; w = w->next) used |= w->workspace == i;
        canvas_round(on, b.x - ox, b.y - oy, b.w, b.h, 6, i == workspace ? th->accent : th->panel_edge,
                     i == workspace ? 255 : used ? 60 : 16);
        draw_text(on, b.x - ox + (b.w - text_width(number)) / 2, b.y - oy, b.w, b.h, number,
                  i == workspace ? th->accent_ink : used ? th->panel_ink : th->panel_dim);
    }
}

/* ---- Startup programs ------------------------------------------------------------------------- */

/* "program arguments", one a line: the user's own list, or everyone's. */
void shell_start(bool after_crash) {
    char own[128], line[256];
    load_menu();
    snprintf(own, sizeof(own), "%s/.startup", getenv("HOME") ? getenv("HOME") : "");
    FILE *f = fopen(own, "re");
    if (f == NULL) f = fopen(STARTUP_FILE, "re");
    while (f && fgets(line, sizeof(line), f)) {
        char *command = trim(line), path[128];
        if (*command == '\0' || *command == '#') continue;
        char *arguments = command + strcspn(command, " \t");
        if (*arguments) *arguments++ = '\0';
        snprintf(path, sizeof(path), "%s%s", strchr(command, '/') ? "" : "/bin/", command);
        start_program(path, trim(arguments));
    }
    if (f) fclose(f);
    if (after_crash) show_notice("The desktop crashed and was started again");
}
