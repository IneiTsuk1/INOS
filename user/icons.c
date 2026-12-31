/* icons: what lies on the wallpaper: the user's home, their trash, and what is
   in the Desktop folder in their home directory. A double click or Enter opens,
   Delete puts it in the trash, F2 or another click on a name changes it where it is,
   and the right button has a menu, also where there is no icon. Files can be cut, copied
   and pasted, and dragged from here to windows, from windows to here, and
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
#include "ui_internal.h"               /* the menu is the toolkit's, and so is the box for a name */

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
#define AGAIN_MS  500               /* after a click on the name of what is chosen: if it was only one, rename */
#define EDIT_H    22
#define CTRL(c)   ((c) & 0x1F)

enum kind { HOME, TRASH, ENTRY, MORE };         /* MORE: the last, when there is no room for them all */
enum action { OPEN = 1, SHOW, CUT, COPY, PASTE, RENAME, REMOVE, COPY_PATH, REFRESH, NEW_FOLDER, NEW_FILE, OPEN_FOLDER, TERMINAL,
              WALLPAPER, HIDE, WITH = 100 };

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

static int menu;                                /* the panel, */
static struct canvas menu_canvas;
static struct ui menu_ui;                       /* what is in it, */
static struct ui_menu lines, beside;            /* and the one beside an item of that */
static struct app_info openers[UI_MENU_ITEMS];  /* the apps in "Open with" */

static struct ui_widget edit = UI_TEXTBOX_INIT; /* a new name, over the old one, */
static char renaming[PATH_MAX];                 /* of this file; or "" */
static struct ui edit_ui;                       /* only for the clipboard */
static int64_t clicked;                         /* on the name of what was chosen: when; or 0 */
static bool has_keys;
static int64_t keys_since;                      /* they are ours, not a window's */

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

/* The item whose name is being changed, or -1. */
static int renamed(void) {
    for (int i = 0; renaming[0] && i < count; i++) if (strcmp(items[i].path, renaming) == 0) return i;
    return -1;
}

static void draw_edit(int i) {
    const struct theme *th = theme();
    ui_place(&edit, MARGIN + i / rows * CELL_W + 1, MARGIN + i % rows * CELL_H + 7 + BIG + 2, CELL_W - 2, EDIT_H);
    canvas_fill(&canvas, edit.x, edit.y, edit.w, edit.h, th->accent);
    canvas_fill(&canvas, edit.x + 1, edit.y + 1, edit.w - 2, edit.h - 2, th->field);
    ui_text_draw(&canvas, &edit, true);
}

static void draw_item(int i) {
    const struct item *it = &items[i];
    int x = MARGIN + i / rows * CELL_W, y = MARGIN + i % rows * CELL_H, size = theme()->text_size;
    size_t length = strlen(it->label), first = font_fit(it->label, length, CELL_W - 12, size);
    bool strong = it->chosen || i == target;
    if (strong) canvas_round(&canvas, x + 3, y + 1, CELL_W - 6, CELL_H - 2, 10, theme()->panel_edge, 60);
    icon_draw(&canvas, x + (CELL_W - BIG) / 2, y + 7, BIG, it->icon);
    y += 7 + BIG + 4;
    if (i == renamed()) {
        draw_edit(i);
        return;
    }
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

/* Start a program in a folder (NULL: where we are), and do not wait for it: main collects
   it when it ends. */
static void start_in(const char *dir, const char *program, const char *first, const char *second, const char *third) {
    char *argv[] = { (char *)program, (char *)first, (char *)second, (char *)third, NULL };
    pid_t pid = fork();
    if (pid < 0) notify("Not opened", strerror(errno), "filemanager");
    if (pid != 0) return;
    if (dir && chdir(dir) < 0) _exit(1);
    execv(program, argv);
    _exit(127);
}

static void start(const char *program, const char *first, const char *second, const char *third) {
    start_in(NULL, program, first, second, third);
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

/* On the clipboard: to paste them, here or in Files. */
static void take(bool moving) {
    int n;
    const char *name;
    char *text = chosen_paths(&n, &name);
    if (text) (moving ? clipboard_cut : clipboard_copy)(panel, text, strlen(text));
    free(text);
}

/* The same in quotes: for a terminal or a letter, not to paste files. */
static void copy_paths(void) {
    size_t size = 1, used = 0;
    for (int i = 0; i < count; i++) size += items[i].chosen ? strlen(items[i].path) + 3 : 0;
    char *text = malloc(size);
    for (int i = 0; text && i < count; i++) {
        if (items[i].chosen) used += (size_t)snprintf(text + used, size - used, "%s\"%s\"", used ? "\n" : "", items[i].path);
    }
    if (used > 0) clipboard_copy(panel, text, used);
    free(text);
}

/* Only paths of files that are there: any other text means nothing here. */
static void paste(bool move) {
    char *text = clipboard_take(panel, NULL), first[PATH_MAX];
    struct stat st;
    if (text && folder[0] && snprintf(first, sizeof(first), "%.*s", (int)strcspn(text, "\n"), text) < (int)sizeof(first) &&
        first[0] == '/' && lstat(first, &st) == 0) put(text, folder, !move);
    free(text);
}

/* ---- A new name, typed over the old one ---- */

static void start_rename(void) {
    int chosen = 0;
    for (int i = 0; i < count; i++) chosen += items[i].chosen;
    clicked = 0;
    if (at < 0 || chosen != 1 || !items[at].chosen || items[at].kind != ENTRY) return;
    const char *name = items[at].label, *dot = items[at].folder ? NULL : strrchr(name, '.');
    ui_text_set(&edit, name);                   /* what is before the ending is selected */
    ui_text_select(&edit, 0, (int)(dot && dot > name ? dot - name : (ptrdiff_t)strlen(name)));
    strcpy(renaming, items[at].path);
    draw();
}

static void choose_path(const char *path) {
    for (int i = 0; i < count; i++) if (strcmp(items[i].path, path) == 0) choose_only(i);
}

/* The new name counts, or (Esc) not. */
static void end_rename(bool save) {
    char from[PATH_MAX], to[PATH_MAX];
    struct stat st;
    const char *name = ui_text(&edit), *problem = NULL;
    if (renaming[0] == '\0') return;
    strcpy(from, renaming);
    renaming[0] = '\0';
    if (save && name[0] && strcmp(name, strrchr(from, '/') + 1) != 0) {
        if (strchr(name, '/') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) problem = "A name has no '/'.";
        else if (name[0] == '.') problem = "It would not show here.";
        else if (!files_join(to, folder, name)) problem = strerror(errno);
        else if (lstat(to, &st) == 0) problem = strerror(EEXIST);
        else if (rename(from, to) < 0) problem = strerror(errno);
        if (problem) notify("Not renamed", problem, "filemanager");
        look();
        choose_path(problem ? from : to);
    }
    draw();
}

/* It is there at once, with a name that is free, and then gets the one that is typed. */
static void make_new(bool is_folder) {
    char path[PATH_MAX];
    int fd = -1;
    if (!files_free_name(path, folder, is_folder ? "New folder" : "New text file.txt") ||
        (is_folder ? mkdir(path, 0777) : (fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666))) < 0) {
        notify(is_folder ? "New folder" : "New text file", strerror(errno), "filemanager");
        return;
    }
    if (fd >= 0) close(fd);
    look();
    choose_only(-1);
    choose_path(path);
    draw();
    start_rename();
}

static void do_it(int action) {
    bool on = setting_is_on(DESKTOP_FILE, "icons", true);
    switch (action) {
    case OPEN:        open_item(at); break;
    case SHOW:        if (at >= 0) open_in_files(items[at].path); break;
    case CUT:         take(true); break;
    case COPY:        take(false); break;
    case PASTE:       clipboard_ask(panel); break;      /* EVENT_PASTE comes */
    case RENAME:      start_rename(); break;
    case REMOVE:      remove_chosen(); break;
    case COPY_PATH:   copy_paths(); break;
    case REFRESH:     look(); draw(); break;
    case NEW_FOLDER:  make_new(true); break;
    case NEW_FILE:    make_new(false); break;
    case OPEN_FOLDER: open_in_files(folder); break;
    case TERMINAL:    start_in(at >= 0 && items[at].folder ? items[at].path : folder, "/bin/terminal", NULL, NULL, NULL); break;
    case WALLPAPER:   start("/bin/settings", "wallpaper", NULL, NULL); break;
    case HIDE:                                  /* EVENT_THEME comes, and then we look again */
        if (setting_set(DESKTOP_FILE, "icons", on ? "off" : "on") < 0 || settings_changed() < 0) {
            notify(FOLDER, strerror(errno), "filemanager");
        }
        break;
    default:
        if (action >= WITH && action < WITH + UI_MENU_ITEMS && at >= 0) start("/bin/app", "run", openers[action - WITH].name, items[at].path);
    }
}

/* ---- The menu, which is a panel of its own: it is above the windows -------------------------------- */

static int add_to(struct ui_menu *m, const char *text, int id, const char *icon, const char *keys) {
    int i = m->count++;
    m->items[i] = text;
    m->ids[i] = id;
    m->icons[i] = icon;
    m->keys[i] = keys;
    return i;
}

static void line_above_next(void) {
    lines.lines[lines.count] = true;
}

static void menu_for_item(const struct item *it, int files) {
    if (files > 0) {
        lines.strip = 4;
        add_to(&lines, "Cut", CUT, "do-cut", NULL);
        add_to(&lines, "Copy", COPY, "do-copy", NULL);
        lines.dim[add_to(&lines, "Rename", RENAME, "do-rename", NULL)] = files != 1;
        add_to(&lines, "Delete", REMOVE, "place-trash", NULL);
    }
    if (files > 1) {
        add_to(&lines, "Copy as path", COPY_PATH, "do-path", "Ctrl+Shift+C");
        return;
    }
    add_to(&lines, "Open", OPEN, "do-open", "Enter");
    if (it->kind != ENTRY) return;
    if (!it->folder) {
        int installed;
        struct app_info *all = apps_installed(&installed);
        for (int a = 0; a < installed && beside.count < UI_MENU_ITEMS; a++) {
            if (apps_opens(&all[a], it->path) == 0) continue;
            openers[beside.count] = all[a];
            const struct app_info *app = &openers[beside.count];
            add_to(&beside, app->title, WITH + beside.count, app->name, NULL);
        }
        free(all);
        if (beside.count == 0) beside.dim[add_to(&beside, "No app opens this", 0, NULL, NULL)] = true;
        lines.subs[add_to(&lines, "Open with", 0, "apps", NULL)] = &beside;
    }
    add_to(&lines, "Show in Files", SHOW, "folder", NULL);
    line_above_next();
    add_to(&lines, "Copy as path", COPY_PATH, "do-path", "Ctrl+Shift+C");
    if (it->folder) add_to(&lines, "Open a terminal here", TERMINAL, "terminal", NULL);
}

static void menu_for_wallpaper(void) {
    bool on = setting_is_on(DESKTOP_FILE, "icons", true);
    lines.ticks[add_to(&lines, "Show the icons", HIDE, NULL, NULL)] = on;
    add_to(&lines, "Refresh", REFRESH, "do-refresh", "F5");
    line_above_next();
    add_to(&lines, "Paste", PASTE, "do-paste", "Ctrl+V");
    add_to(&beside, "Folder", NEW_FOLDER, "folder", NULL);
    add_to(&beside, "Text file", NEW_FILE, "file-text", NULL);
    lines.subs[add_to(&lines, "New", 0, "do-new", NULL)] = &beside;
    line_above_next();
    add_to(&lines, "Open this folder in Files", OPEN_FOLDER, "folder", NULL);
    add_to(&lines, "Open a terminal here", TERMINAL, "terminal", NULL);
    line_above_next();
    add_to(&lines, "Change the wallpaper", WALLPAPER, "place-pictures", NULL);
}

static void show_menu(bool show, int x, int y) {
    struct display_message m = { .type = DISPLAY_SHOW, .id = PANEL_MENU, .key = show, .x = x, .y = y };
    panel_ask(menu, &m, NULL, NULL);
}

/* At x, y of the panel, for the item there or for the wallpaper (-1). The panel has
   room for the menu beside it too, at the side where the screen has that. */
static void open_menu(int item, int x, int y) {
    struct display_message m = { .type = DISPLAY_SCREEN };
    int files = 0, w, h, wide = 0, high = 0;
    if (folder[0] == '\0' || panel_ask(panel, &m, NULL, NULL) < 0) return;
    for (int i = 0; i < count; i++) files += items[i].chosen && items[i].kind == ENTRY;
    lines = beside = (struct ui_menu){ .title = "", .roomy = true };
    if (item >= 0) menu_for_item(&items[item], files);
    else menu_for_wallpaper();
    ui_menu_size(&lines, &w, &h);
    if (beside.count > 0) ui_menu_size(&beside, &wide, &high);
    if (high < h) high = h;
    y += m.x;
    if (x + w + UI_MENU_SHADOW > m.width) x -= w;
    if (y + h + UI_MENU_SHADOW > m.y) y = y - h > m.x ? y - h : m.x;
    bool at_right = x + w + wide + UI_MENU_SHADOW <= m.width;
    if (x < 0) x = 0;
    int left = UI_MENU_SHADOW + (at_right ? 0 : wide);
    resize(menu, &menu_canvas, w + wide + 2 * UI_MENU_SHADOW, high + 2 * UI_MENU_SHADOW);
    menu_ui = (struct ui){ .window = menu, .width = menu_canvas.width, .height = menu_canvas.height, .pixels = menu_canvas.pixels,
                           .clear = true, .focus = -1, .held = -1, .open_menu = -1, .menu_line = -1, .press_x = left, .press_y = UI_MENU_SHADOW };
    ui_popup(&menu_ui, &lines);
    show_menu(true, x - left, y - UI_MENU_SHADOW);
}

/* What came for the menu. False: the desktop has gone. */
static bool menu_events(bool *any) {
    struct window_event e;
    int got = 0;
    if (menu_ui.open_menu < 0) {                /* only that it is hidden, and the like */
        while ((got = window_event(menu, &e, 0)) > 0 && e.type != EVENT_CLOSE) { }
        return got == 0;
    }
    struct ui_action a = ui_wait(&menu_ui, 1);
    if (a.kind == UI_CLOSED) return false;
    if (a.kind != UI_NOTHING) *any = true;      /* there may be more */
    if (menu_ui.open_menu < 0) show_menu(false, 0, 0);
    if (a.kind == UI_MENU) do_it(a.id);
    return true;
}

/* ---- The mouse and the keys --------------------------------------------------------------------------- */

static int held, press_x, press_y;
static bool may_drag;                           /* the button went down on an item, */
static bool may_rename;                         /* and it is on its name, */
static bool in_edit;                            /* or in the box for a new one */

static void press(const struct window_event *e) {
    static int64_t last;
    static int last_item = -1;
    int i = item_at(e->x, e->y), chosen = 0;
    for (int j = 0; j < count; j++) chosen += items[j].chosen;
    may_drag = i >= 0;
    /* On the name of the only chosen one, and not to get here from a window. */
    may_rename = i >= 0 && chosen == 1 && items[i].chosen && items[i].kind == ENTRY && !e->modifiers && has_keys &&
                 now_ms() - keys_since > AGAIN_MS && (e->y - MARGIN) % CELL_H >= 7 + BIG;
    press_x = e->x;
    press_y = e->y;
    if (i >= 0 && (e->modifiers & INPUT_CTRL)) {
        items[i].chosen = !items[i].chosen;
        at = i;
        last_item = -1;
    } else if (i >= 0 && i == last_item && now_ms() - last < DOUBLE_MS) {
        may_drag = may_rename = false;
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
    may_drag = may_rename = false;
    if (text == NULL) return;
    if (n == 1) snprintf(label, sizeof(label), "%.60s", name);
    else snprintf(label, sizeof(label), "%d items", n);
    dragging = drag_start(panel, DRAG_FILES, text, strlen(text), label) == 0;
    free(text);
}

static void mouse(const struct window_event *e) {
    int down = e->buttons & ~held, up = held & ~e->buttons;
    held = e->buttons;
    if (down) clicked = 0;
    if (down && renaming[0]) {
        in_edit = (down & MOUSE_LEFT) && e->x >= edit.x && e->x < edit.x + edit.w && e->y >= edit.y && e->y < edit.y + edit.h;
        if (in_edit) ui_text_press(&edit, e->x, e->y, e->modifiers & INPUT_SHIFT);
        else end_rename(true);
    }
    if (in_edit) {                              /* until the button is up again */
        if (!down && (held & MOUSE_LEFT)) ui_text_press(&edit, e->x, e->y, true);
        in_edit = held & MOUSE_LEFT;
        draw();
        return;
    }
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
    if ((up & MOUSE_LEFT) && may_rename) clicked = now_ms();
    if (up & MOUSE_LEFT) may_rename = false;
}

static void press_key(int key, int modifiers) {
    int to = at;
    clicked = 0;
    if (renaming[0]) {
        if (key == '\n' || key == '\t') end_rename(true);
        else if (key == 27) end_rename(false);
        else if (ui_text_key(&edit_ui, &edit, key, modifiers)) draw();
        return;
    }
    if (key == KEY_F2 || key == CTRL('R')) {
        start_rename();
        return;
    }
    if (key == KEY_F5) do_it(REFRESH);
    if (key == CTRL('C') && (modifiers & INPUT_SHIFT)) copy_paths();
    else if (key == CTRL('C')) take(false);
    if (key == CTRL('X')) take(true);
    if (key == CTRL('V')) do_it(PASTE);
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
    case EVENT_KEY:        press_key(e->key, e->modifiers); break;
    case EVENT_FOCUS:                           /* the keys went to a window, or came back */
        has_keys = e->key;
        keys_since = now_ms();
        clicked = 0;
        if (!has_keys) end_rename(true);
        break;
    case EVENT_PASTE:
        if (renaming[0]) {
            size_t length;
            char *text = clipboard_take(panel, &length);
            if (text) ui_text_paste(&edit, text, length);
            free(text);
            draw();
        } else {
            paste(e->key == 1);
        }
        break;
    case EVENT_DRAG: case EVENT_DROP: dragged(e); break;
    case EVENT_DRAG_LEAVE: target = -1; draw(); break;
    case EVENT_DRAG_END:                        /* the desktop had the mouse: the button is up */
        dragging = false;
        held = 0;
        break;
    case EVENT_THEME:
        end_rename(true);
        look();
        draw();
        break;
    case PANEL_CHANGED: {                       /* the dock came or went, perhaps */
        int was = rows;
        find_room();
        if (rows == was) break;
        end_rename(true);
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
    edit_ui.window = panel;
    menu_ui = (struct ui){ .window = menu, .focus = -1, .held = -1, .open_menu = -1 };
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
        if (!menu_events(&any)) return 0;
        bool done = false;
        while (waitpid(-1, NULL, WNOHANG) > 0) done = true;
        if (done || now_ms() - looked >= LOOK_MS) {
            looked = now_ms();
            if (count > 0 && !dragging && renaming[0] == '\0' && files_look(folder) != seen) {
                look();
                draw();
            }
        }
        if (clicked && now_ms() - clicked >= AGAIN_MS) start_rename();
        if (!any) poll(fds, 2, clicked ? AGAIN_MS / 4 : LOOK_MS);
    }
}
