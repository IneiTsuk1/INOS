/* icons: what lies on the wallpaper: the user's home, their trash, and what is
   in the Desktop folder in their home directory. A double click or Enter opens,
   Delete puts it in the trash, and the right button has a menu, also where there
   is no icon. Files can be dragged from here to windows, from windows to here, and
   on a folder or the trash (with Ctrl they are copied, not moved). The desktop
   starts this (user/desktop/shell.c), and gives it the mouse on all of the
   wallpaper. Files, the file manager, does everything else. */
#include "libc.h"
#include "apps.h"
#include "files.h"
#include "font.h"
#include "icon.h"
#include "panel.h"
#include "settings.h"
#include "theme.h"
#include "trash.h"

#define FOLDER    "Desktop"
#define CELL_W    100
#define CELL_H    100
#define MARGIN    6
#define BIG       48
#define LINE_H    17                /* of a name, which has two at most */
#define MOST      200
#define LOOK_MS   2000              /* how often to see if something changed */
#define DOUBLE_MS 400
#define AWAY      4                 /* pixels: less is a click by an unsteady hand */
#define MENU_W    200
#define MENU_LINE 28
#define MENU_PAD  6
#define MENU_MOST 6
#define CTRL(c)   ((c) & 0x1F)

enum kind { HOME, TRASH, ENTRY, MORE };         /* MORE: the last, when there is no room for them all */
enum action { OPEN, SHOW, REMOVE, NEW_FOLDER, OPEN_FOLDER, WALLPAPER, HIDE };

struct item {
    enum kind kind;
    bool folder, chosen;
    char label[256], path[PATH_MAX];
    const char *icon;
};

static struct item items[MOST];
static int count;
static char folder[PATH_MAX];                   /* "": the user has no home directory */
static uint32_t seen;                           /* what was in it, in one number */
static int panel, rows = 1, columns = 1;        /* how many cells there is room for */
static struct canvas canvas;
static int at = -1;                             /* the last one chosen, for the arrow keys */
static int target = -1;                         /* what is dragged would go in there */
static bool dragging;                           /* that is ours */

static int menu, menu_count, menu_line = -1;
static struct canvas menu_canvas;
static struct { const char *text; enum action action; } menu_items[MENU_MOST];

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---- What there is ------------------------------------------------------------------- */

static struct item *add(enum kind kind, const char *label, const char *path, const char *icon, bool is_folder) {
    struct item *it = &items[count++];
    it->kind = kind;
    it->folder = is_folder;
    it->chosen = false;
    it->icon = icon;
    snprintf(it->label, sizeof(it->label), "%s", label);
    snprintf(it->path, sizeof(it->path), "%s", path);
    return it;
}

static int compare(const void *a, const void *b) {
    const struct item *x = a, *y = b;
    if (x->folder != y->folder) return x->folder ? -1 : 1;
    int by_name = strcasecmp(x->label, y->label);
    return by_name ? by_name : strcmp(x->label, y->label);
}

static void find_room(void) {
    struct display_message m = { .type = DISPLAY_SCREEN };
    if (panel_ask(panel, &m, NULL, NULL) < 0) return;
    rows = (m.y - m.x - 2 * MARGIN) / CELL_H;
    columns = (m.width - 2 * MARGIN) / CELL_W;
    if (rows < 1) rows = 1;
    if (columns < 1) columns = 1;
}

/* Read the folder again. What was chosen stays chosen, by its path. */
static void look(void) {
    char *chosen[MOST];
    int chosen_count = 0, room = rows * columns < MOST ? rows * columns : MOST, left = 0;
    for (int i = 0; i < count; i++) {
        if (items[i].chosen && (chosen[chosen_count] = strdup(items[i].path)) != NULL) chosen_count++;
    }
    count = 0;
    at = target = -1;
    seen = 0;
    if (folder[0] && setting_is_on(DESKTOP_FILE, "icons", true)) {
        if (mkdir(folder, 0755) < 0 && errno != EEXIST) notify(FOLDER, strerror(errno), "filemanager");
        seen = files_look(folder);
        add(HOME, "Home", getenv("HOME"), "folder-home", true);
        if (trash_dir()[0] && count < room) add(TRASH, "Trash", trash_dir(), "trash", true);
        int first = count;
        DIR *d = opendir(folder);
        for (struct dirent *e; d && (e = readdir(d)) != NULL; ) {
            char path[PATH_MAX];
            struct stat st;
            if (e->d_name[0] == '.' || !files_join(path, folder, e->d_name) ||
                (stat(path, &st) < 0 && lstat(path, &st) < 0)) continue;
            if (count < room) add(ENTRY, e->d_name, path, icon_for_file(e->d_name, &st), S_ISDIR(st.st_mode));
            else left++;
        }
        if (d) closedir(d);
        qsort(items + first, (size_t)(count - first), sizeof(items[0]), compare);
        if (left > 0) {
            char label[32];
            snprintf(label, sizeof(label), "%d more", left + 1);
            count--;
            add(MORE, label, folder, "folder", true);
        }
    }
    for (int i = 0; i < count; i++) {
        for (int c = 0; c < chosen_count; c++) if (strcmp(items[i].path, chosen[c]) == 0) items[i].chosen = true;
        if (items[i].chosen && at < 0) at = i;
    }
    while (chosen_count > 0) free(chosen[--chosen_count]);
}

/* ---- Drawing ---------------------------------------------------------------------------- */

/* A picture of another size for a panel. */
static void resize(int window, struct canvas *c, int w, int h) {
    if (c->pixels && c->width == w && c->height == h) return;
    if (c->pixels) window_unmap(c->pixels, c->width, c->height);
    if (window_resize(window, w, h) < 0) exit(1);
    *c = (struct canvas){ window_map(window, w, h), w, h, w };
    if (c->pixels == NULL) exit(1);
}

/* A line of a name, in the middle of its cell. */
static void draw_line(int x, int y, const char *text, bool strong) {
    const struct theme *th = theme();
    int room = CELL_W - 12, w = font_width(text, th->text_size);
    if (w > room) w = room;
    x += (CELL_W - w) / 2;
    canvas_round(&canvas, x - 5, y, w + 10, LINE_H, 6, strong ? th->accent : th->panel, strong ? 255 : 150);
    font_draw_in(&canvas, x, y + (LINE_H - font_height(th->text_size)) / 2, w + 1, text,
                 strong ? th->accent_ink : th->panel_ink, th->text_size);
}

static void draw_item(int i) {
    const struct item *it = &items[i];
    int x = MARGIN + i / rows * CELL_W, y = MARGIN + i % rows * CELL_H, size = theme()->text_size;
    size_t length = strlen(it->label), first = font_fit(it->label, length, CELL_W - 12, size);
    bool strong = it->chosen || i == target;
    if (strong) canvas_round(&canvas, x + 3, y + 1, CELL_W - 6, CELL_H - 2, 10, theme()->panel_edge, 60);
    icon_draw(&canvas, x + (CELL_W - BIG) / 2, y + 7, BIG, it->icon);
    y += 7 + BIG + 4;
    if (first == length || first == 0) {
        draw_line(x, y, it->label, strong);
        return;
    }
    char line[sizeof(it->label)];
    for (size_t n = first; n > 0; n--) {        /* rather between two words */
        if (it->label[n] != ' ' && it->label[n - 1] != '_' && it->label[n - 1] != '-') continue;
        first = n;
        break;
    }
    snprintf(line, sizeof(line), "%.*s", (int)first, it->label);
    draw_line(x, y, line, strong);
    draw_line(x, y + LINE_H, it->label + first + (it->label[first] == ' '), strong);
}

static void draw(void) {
    int across = (count + rows - 1) / rows, down = count < rows ? count : rows;
    resize(panel, &canvas, count ? 2 * MARGIN + across * CELL_W : 1, count ? 2 * MARGIN + down * CELL_H : 1);
    canvas_clear(&canvas, 0, 0, canvas.width, canvas.height);
    for (int i = 0; i < count; i++) draw_item(i);
    window_update(panel, 0, 0, canvas.width, canvas.height);
}

static int item_at(int x, int y) {
    x -= MARGIN;
    y -= MARGIN;
    if (x < 0 || y < 0 || y >= rows * CELL_H) return -1;
    int i = x / CELL_W * rows + y / CELL_H;
    return i < count ? i : -1;
}

/* ---- Choosing ------------------------------------------------------------------------------ */

static void choose_only(int i) {
    for (int j = 0; j < count; j++) items[j].chosen = j == i;
    at = i;
}

/* The chosen files' paths, each on a line: not the user's home and the like.
   NULL: there are none. */
static char *chosen_paths(int *n, const char **name) {
    size_t size = 1, used = 0;
    *n = 0;
    for (int i = 0; i < count; i++) {
        if (!items[i].chosen || items[i].kind != ENTRY) continue;
        size += strlen(items[i].path) + 1;
        *name = items[i].label;
        ++*n;
    }
    char *text = *n > 0 ? malloc(size) : NULL;
    for (int i = 0; text && i < count; i++) {
        if (items[i].chosen && items[i].kind == ENTRY) used += (size_t)snprintf(text + used, size - used, "%s\n", items[i].path);
    }
    return text;
}

/* ---- Doing something with them ----------------------------------------------------------------- */

/* Start a program, and do not wait for it: main collects it when it ends. */
static void start(const char *program, const char *first, const char *second, const char *third) {
    char *argv[] = { (char *)program, (char *)first, (char *)second, (char *)third, NULL };
    pid_t pid = fork();
    if (pid < 0) notify("Not opened", strerror(errno), "filemanager");
    if (pid != 0) return;
    execv(program, argv);
    _exit(127);
}

static void open_in_files(const char *path) {
    start("/bin/app", "run", "filemanager", path);
}

static void open_item(int i) {
    struct app_info app;
    if (i < 0 || i >= count) return;
    const struct item *it = &items[i];
    const char *dot = strrchr(it->label, '.');
    if (access(it->path, R_OK) < 0) notify("Not opened", strerror(errno), "filemanager");
    else if (it->folder) open_in_files(it->path);
    /* Files asks before it installs a package or runs a program. */
    else if ((dot && strcasecmp(dot, APP_PACKAGE) == 0) || !apps_for_file(it->path, &app)) open_in_files(it->path);
    else start("/bin/app", "run", app.name, it->path);
}

/* Is `path` this folder, or in it? */
static bool is_in(const char *path, const char *dir) {
    size_t n = strlen(dir);
    return strncmp(path, dir, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

/* One path into the folder `to`, "" for the trash. NULL, or what went wrong. */
static const char *put_one(char *path, const char *to, bool copy) {
    char place[PATH_MAX], from[PATH_MAX], real[PATH_MAX];
    if (to[0] == '\0') {
        bool stayed;
        int left;
        return trash_put(&path, 1, &stayed, &left) ? NULL : "It cannot go to the trash.";
    }
    char *slash = strrchr(path, '/');
    if (slash == path || !realpath(to, real)) return strerror(EINVAL);
    snprintf(from, sizeof(from), "%.*s", (int)(slash - path), path);
    if (!copy && realpath(from, place) && strcmp(place, real) == 0) return NULL;    /* it is there */
    if (realpath(path, from) && is_in(real, from)) return "A folder cannot go into itself.";
    if (!files_free_name(place, to, slash + 1)) return strerror(errno);
    int error = copy ? files_copy(path, place, NULL) : files_move(path, place, NULL);
    return error ? strerror(error) : NULL;
}

/* Put the files with these paths, one a line, in a folder. It may take long: a
   child does it. What has the same name stays, and the new one gets another. */
static void put(char *text, const char *to, bool copy) {
    pid_t pid = fork();
    if (pid < 0) notify("Not done", strerror(errno), "filemanager");
    if (pid != 0) return;
    close(panel);                               /* or the desktop would think that we still run */
    close(menu);
    int failed = 0;
    char title[64], why[80] = "", *save;
    for (char *path = strtok_r(text, "\n", &save); path; path = strtok_r(NULL, "\n", &save)) {
        const char *problem = path[0] == '/' ? put_one(path, to, copy) : strerror(EINVAL);
        if (problem == NULL) continue;
        if (failed++ == 0) snprintf(title, sizeof(title), "%.20s stays", strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
        snprintf(why, sizeof(why), "%s", problem);
    }
    if (failed > 1) snprintf(title, sizeof(title), "%d files stay", failed);
    if (failed) notify(title, why, "filemanager");
    _exit(0);
}

static void remove_chosen(void) {
    int n;
    const char *name;
    char *text = chosen_paths(&n, &name);
    if (text) put(text, "", false);
    free(text);
}

static void make_folder(void) {
    char path[PATH_MAX];
    if (!files_free_name(path, folder, "New folder") || mkdir(path, 0777) < 0) {
        notify("New folder", strerror(errno), "filemanager");
        return;
    }
    look();
    for (int i = 0; i < count; i++) if (strcmp(items[i].path, path) == 0) choose_only(i);
    draw();
}

static void do_it(enum action action) {
    bool on = setting_is_on(DESKTOP_FILE, "icons", true);
    switch (action) {
    case OPEN:        open_item(at); break;
    case SHOW:        if (at >= 0) open_in_files(items[at].path); break;
    case REMOVE:      remove_chosen(); break;
    case NEW_FOLDER:  make_folder(); break;
    case OPEN_FOLDER: open_in_files(folder); break;
    case WALLPAPER:   start("/bin/settings", "wallpaper", NULL, NULL); break;
    case HIDE:                                  /* EVENT_THEME comes, and then we look again */
        if (setting_set(DESKTOP_FILE, "icons", on ? "off" : "on") < 0 || settings_changed() < 0) {
            notify(FOLDER, strerror(errno), "filemanager");
        }
        break;
    }
}

/* ---- The menu, which is a panel of its own: it is above the windows -------------------------------- */

static void menu_add(const char *text, enum action action) {
    menu_items[menu_count].text = text;
    menu_items[menu_count++].action = action;
}

static void draw_menu(void) {
    const struct theme *th = theme();
    resize(menu, &menu_canvas, MENU_W, 2 * MENU_PAD + menu_count * MENU_LINE);
    canvas_clear(&menu_canvas, 0, 0, menu_canvas.width, menu_canvas.height);
    for (int i = 0; i < menu_count; i++) {
        int y = MENU_PAD + i * MENU_LINE;
        bool here = i == menu_line;
        if (here) canvas_round(&menu_canvas, MENU_PAD, y, MENU_W - 2 * MENU_PAD, MENU_LINE, 8, th->accent, 255);
        font_draw_in(&menu_canvas, MENU_PAD + 10, y + (MENU_LINE - font_height(th->text_size)) / 2, MENU_W - 2 * MENU_PAD - 20,
                     menu_items[i].text, here ? th->accent_ink : th->panel_ink, th->text_size);
    }
    window_update(menu, 0, 0, menu_canvas.width, menu_canvas.height);
}

static void show_menu(bool show, int x, int y) {
    struct display_message m = { .type = DISPLAY_SHOW, .id = PANEL_MENU, .key = show, .x = x, .y = y };
    panel_ask(menu, &m, NULL, NULL);
}

/* At x, y of the panel, for the item there or for the wallpaper (-1). */
static void open_menu(int item, int x, int y) {
    struct display_message m = { .type = DISPLAY_SCREEN };
    int files = 0;
    if (folder[0] == '\0' || panel_ask(panel, &m, NULL, NULL) < 0) return;
    for (int i = 0; i < count; i++) files += items[i].chosen && items[i].kind == ENTRY;
    menu_count = 0;
    menu_line = -1;
    if (item >= 0) {
        menu_add("Open", OPEN);
        if (items[item].kind == ENTRY) menu_add("Show in Files", SHOW);
        if (files > 0) menu_add("Move to the trash", REMOVE);
    } else {
        menu_add("New folder", NEW_FOLDER);
        menu_add("Open this folder in Files", OPEN_FOLDER);
        menu_add("Change the wallpaper", WALLPAPER);
        menu_add(setting_is_on(DESKTOP_FILE, "icons", true) ? "Hide the icons" : "Show the icons", HIDE);
    }
    draw_menu();
    show_menu(true, x, m.x + y);
}

static void menu_event(const struct window_event *e) {
    static int held;
    int line = menu_line, picked = -1;
    if (e->type == EVENT_FOCUS || e->type == PANEL_LEAVE) line = -1;
    if (e->type == EVENT_FOCUS) held = 0;
    if (e->type == EVENT_MOUSE) {
        line = e->y < MENU_PAD ? -1 : (e->y - MENU_PAD) / MENU_LINE;
        if (line >= menu_count) line = -1;
        if ((e->buttons & MOUSE_LEFT) && !(held & MOUSE_LEFT)) picked = line;
        held = e->buttons;
    }
    if (e->type == EVENT_KEY) {
        if (e->key == KEY_DOWN) line = (line + 1) % menu_count;
        if (e->key == KEY_UP) line = line <= 0 ? menu_count - 1 : line - 1;
        if (e->key == '\n') picked = line;
        if (e->key == 27) show_menu(false, 0, 0);
    }
    if ((line != menu_line || e->type == EVENT_THEME) && menu_count > 0) {
        menu_line = line;
        draw_menu();
    }
    if (picked < 0) return;
    show_menu(false, 0, 0);
    do_it(menu_items[picked].action);
}

/* ---- The mouse and the keys --------------------------------------------------------------------------- */

static int held, press_x, press_y;
static bool may_drag;                           /* the button went down on an item */

static void press(const struct window_event *e) {
    static int64_t last;
    static int last_item = -1;
    int i = item_at(e->x, e->y);
    may_drag = i >= 0;
    press_x = e->x;
    press_y = e->y;
    if (i >= 0 && (e->modifiers & INPUT_CTRL)) {
        items[i].chosen = !items[i].chosen;
        at = i;
        last_item = -1;
    } else if (i >= 0 && i == last_item && now_ms() - last < DOUBLE_MS) {
        may_drag = false;
        last_item = -1;
        open_item(i);
    } else {
        /* One of several stays with the others, to drag them all. */
        if (i < 0 || !items[i].chosen) choose_only(i);
        at = i;
        last_item = i;
        last = now_ms();
    }
    draw();
}

static void drag(void) {
    char label[80];
    int n;
    const char *name;
    char *text = chosen_paths(&n, &name);
    may_drag = false;
    if (text == NULL) return;
    if (n == 1) snprintf(label, sizeof(label), "%.60s", name);
    else snprintf(label, sizeof(label), "%d items", n);
    dragging = drag_start(panel, DRAG_FILES, text, strlen(text), label) == 0;
    free(text);
}

static void mouse(const struct window_event *e) {
    int down = e->buttons & ~held, up = held & ~e->buttons;
    held = e->buttons;
    if (down & MOUSE_LEFT) press(e);
    if (down & MOUSE_RIGHT) {
        int i = item_at(e->x, e->y);
        if (i < 0 || !items[i].chosen) choose_only(i);
        at = i;
        draw();
        open_menu(i, e->x, e->y);
    }
    if ((held & MOUSE_LEFT) && may_drag && (abs(e->x - press_x) > AWAY || abs(e->y - press_y) > AWAY)) drag();
    if ((up & MOUSE_LEFT) && may_drag && !(e->modifiers & INPUT_CTRL) && at >= 0) {     /* a click on one of several */
        choose_only(at);
        draw();
    }
}

static void press_key(int key) {
    int to = at;
    if (key == '\n') open_item(at);
    if (key == KEY_DELETE) remove_chosen();
    if (key == CTRL('A')) for (int i = 0; i < count; i++) items[i].chosen = items[i].kind == ENTRY;
    if (key == 27) to = -1;
    if (key == KEY_DOWN) to++;
    if (key == KEY_UP) to--;
    if (key == KEY_RIGHT) to += rows;
    if (key == KEY_LEFT) to -= rows;
    if (key == KEY_DOWN || key == KEY_UP || key == KEY_LEFT || key == KEY_RIGHT) {
        if (at < 0) to = 0;
        else if (to < 0 || to >= count) to = at;
    }
    if (to != at && to < count) choose_only(to);
    draw();
}

/* What is dragged over us may go on a folder, on the trash, or on the wallpaper:
   that is the Desktop folder. */
static void dragged(const struct window_event *e) {
    int i = item_at(e->x, e->y);
    if (i >= 0 && (!items[i].folder || (dragging && items[i].chosen))) i = -1;
    bool yes = e->kind == DRAG_FILES && folder[0] && (i >= 0 || !dragging);
    if (e->type == EVENT_DRAG) drag_accept(panel, yes);
    if (e->type == EVENT_DROP) {
        char *text = drag_take(panel, NULL);
        if (text && yes) put(text, i < 0 ? folder : items[i].kind == TRASH ? "" : items[i].path, e->modifiers & INPUT_CTRL);
        free(text);
        i = -1;
    }
    if (!yes) i = -1;
    if (i == target) return;
    target = i;
    draw();
}

static void event(const struct window_event *e) {
    switch (e->type) {
    case EVENT_MOUSE:      mouse(e); break;
    case EVENT_KEY:        press_key(e->key); break;
    case EVENT_DRAG: case EVENT_DROP: dragged(e); break;
    case EVENT_DRAG_LEAVE: target = -1; draw(); break;
    case EVENT_DRAG_END:                        /* the desktop had the mouse: the button is up */
        dragging = false;
        held = 0;
        break;
    case EVENT_THEME:
        look();
        draw();
        break;
    case PANEL_CHANGED: {                       /* the dock came or went, perhaps */
        int was = rows;
        find_room();
        if (rows == was) break;
        look();
        draw();
        break;
    }
    }
}

/* It ends the poll in main: what a child copied or moved shows at once. */
static void on_child(int sig) {
    (void)sig;
}

int main(void) {
    const char *home = getenv("HOME");
    panel = panel_open(PANEL_ICONS, 1, 1, 0);
    menu = panel < 0 ? -1 : panel_open(PANEL_MENU, 1, 1, 0);
    if (menu < 0) {
        fprintf(stderr, "icons: the desktop starts this (%s)\n", strerror(errno));
        return 1;
    }
    if (home == NULL || home[0] != '/' || access(home, W_OK) < 0 || !files_join(folder, home, FOLDER)) folder[0] = '\0';
    signal(SIGCHLD, on_child);
    canvas_keep_alpha();
    find_room();
    look();
    draw();
    int64_t looked = now_ms();
    for (;;) {
        struct pollfd fds[2] = { { .fd = panel, .events = POLLIN }, { .fd = menu, .events = POLLIN } };
        struct window_event e;
        bool any = false;
        int got;
        /* First what came while panel_ask waited for its answer: poll does not see that. */
        while ((got = window_event(panel, &e, 0)) > 0 && e.type != EVENT_CLOSE) {
            event(&e);
            any = true;
        }
        if (got != 0) return got < 0;
        while ((got = window_event(menu, &e, 0)) > 0 && e.type != EVENT_CLOSE) {
            menu_event(&e);
            any = true;
        }
        if (got != 0) return got < 0;
        bool done = false;
        for (pid_t pid; (pid = waitpid(-1, NULL, WNOHANG)) > 0; ) done = true;
        if (done || now_ms() - looked >= LOOK_MS) {
            looked = now_ms();
            if (count > 0 && !dragging && files_look(folder) != seen) {
                look();
                draw();
            }
        }
        if (!any) poll(fds, 2, LOOK_MS);
    }
}
