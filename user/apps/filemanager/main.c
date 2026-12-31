/* Files, the file manager, laid out as the one of Windows 11: tabs; where we are,
   and a search; a bar with what can be done; the places at the left, and what is in
   the folder at the right.
   A double click or Enter opens; the right button has a menu; files can be
   dragged into folders, to the places at the left, and to and from other
   windows (with Ctrl they are copied, not moved).

   `app run filemanager [FOLDER | FILE]`: with a file, it is chosen in its folder */
#include "filemanager.h"
#include "font.h"
#include "icon.h"
#include "settings.h"
#include "theme.h"

#define TABS_H    36
#define GO_Y      42                    /* back, forward, up, the address, the search, */
#define DO_Y      80                    /* and what can be done */
#define BUTTON_H  30
#define TOP_H     118                   /* all of those */
#define HEADS_H   28
#define LOW_H     28                    /* the line at the bottom */
#define SIDE_W    174
#define PANE_W    230
#define PAD       8
#define MOST      5000                  /* items shown of a folder */
#define HISTORY   40
#define PLACES    32
#define DEEPEST   12                    /* folders in folders that a search looks into */
#define SEARCH_MS 1500                  /* and for how long, at most */
#define TYPING_MS 300                   /* it waits for a pause this long */
#define AGAIN_MS  500                   /* after a click on the name of what is chosen: if it was only one, rename */
#define LOOK_MS   2000                  /* how often to see if something changed */
#define CTRL(c)   ((c) & 0x1F)

enum { OPEN = 1, CUT, COPY, PASTE, RENAME, TRASH, DELETE, PROPERTIES, NEW_FOLDER, NEW_FILE, SELECT_ALL, HIDDEN,
       TERMINAL, RESTORE, EMPTY_TRASH, ALWAYS_WITH, NEW_WINDOW, NEW_TAB, COPY_PATH, REFRESH,
       AS_ICONS, AS_ROWS, PANE, UPWARDS, DOWNWARDS, BY = 50, PLACE_OPEN = 60, PLACE_TAB, PLACE_WINDOW, WITH = 100 };

struct item {
    char *name;
    const char *icon;
    char note[80], kind[24];
    bool folder;
    uint64_t size, changed;
};

static struct ui ui;
static struct ui_widget back = UI_ICON_BUTTON_INIT("back", "Back"), forward = UI_ICON_BUTTON_INIT("forward", "Forward");
static struct ui_widget up = UI_ICON_BUTTON_INIT("up", "Up"), again = UI_ICON_BUTTON_INIT("do-refresh", "Refresh");
static struct ui_widget where = UI_TEXTBOX_INIT, search = UI_TEXTBOX_INIT, side = UI_ICONS_INIT(UI_VIEW_SIDE);
static struct ui_widget list = UI_ICONS_INIT(UI_VIEW_ROWS), status = UI_LABEL_INIT("");
static struct ui_widget add = { .kind = UI_BUTTON, .icon = "do-new", .label = "New", .words = true, .opens = true };
static struct ui_widget b_cut = UI_ICON_BUTTON_INIT("do-cut", "Cut"), b_copy = UI_ICON_BUTTON_INIT("do-copy", "Copy");
static struct ui_widget b_paste = UI_ICON_BUTTON_INIT("do-paste", "Paste"), b_rename = UI_ICON_BUTTON_INIT("do-rename", "Rename");
static struct ui_widget b_trash = UI_ICON_BUTTON_INIT("place-trash", "Delete"), more = UI_ICON_BUTTON_INIT("do-more", "More");
static struct ui_widget sort = { .kind = UI_BUTTON, .icon = "do-sort", .label = "Sort", .words = true, .opens = true };
static struct ui_widget view = { .kind = UI_BUTTON, .icon = "view-rows", .label = "View", .words = true, .opens = true };
static struct ui_widget b_pane = { .kind = UI_BUTTON, .icon = "do-pane", .label = "Details", .words = true };
static struct ui_widget empty = { .kind = UI_BUTTON, .icon = "place-trash", .label = "Empty the trash", .words = true };   /* in the trash, */
static struct ui_widget restore = { .kind = UI_BUTTON, .icon = "do-back", .label = "Put back", .words = true };            /* for New and the rest */
static struct ui_widget as_rows = UI_ICON_BUTTON_INIT("view-rows", "Details"), as_icons = UI_ICON_BUTTON_INIT("view-grid", "Large icons");
static struct ui_widget under_bar = UI_DRAWING_INIT(draw_line), beside_side = UI_DRAWING_INIT(draw_line), over_status = UI_DRAWING_INIT(draw_line);

static struct ui_widget name_box = { .kind = UI_TEXTBOX, .over = true, .hidden = true };     /* a new name, over the old one, */
static int renaming = -1;               /* that of this item; or -1 */

static char dir[PATH_MAX];              /* the folder that shows, from the root */
static struct item *items;
static const char **names, **icons, **notes;    /* the same, as the toolkit wants it */
static bool *marks;
static int count, room;
static bool hidden_too, cut_more;
static int order = SORT_NAME;
static bool backwards, pane_on;        /* backwards: from Z to A, the newest first, the largest first */
static int columns = SORTS - 1;         /* of notes: what there is room for */
static uint32_t seen;                   /* what was in the folder, in one number */
static char said[200];

/* A tab: where it is (trail[at], which `dir` is too for the one that shows), where
   it was, and with Back, where it was then. */
static struct tab {
    char *trail[HISTORY];
    int at, end;
    char *chosen;                       /* the item to choose when it shows again, or NULL */
} tabs[TABS_MOST];
static int tab_count, now;
static bool done;                       /* the last tab was closed */
static bool tab_dragged;                /* the one that shows */

static struct place { char label[32], path[128]; const char *icon; } places[PLACES];
static const char *place_names[PLACES], *place_icons[PLACES];
static int place_count;

/* ---- What is in a folder -------------------------------------------------------------- */

static int compare(const void *a, const void *b) {
    const struct item *x = a, *y = b;
    int way = 0;
    if (x->folder != y->folder) return x->folder ? -1 : 1;
    if (order == SORT_DATE) way = (x->changed > y->changed) - (x->changed < y->changed);
    if (order == SORT_SIZE) way = (x->size > y->size) - (x->size < y->size);
    if (order == SORT_KIND) way = strcasecmp(x->kind, y->kind);
    if (way == 0 && order != SORT_NAME) return strcasecmp(x->name, y->name);
    if (way == 0) way = strcasecmp(x->name, y->name);
    if (way == 0) way = strcmp(x->name, y->name);
    return backwards ? -way : way;
}

static bool shows(const char *name) {
    return strcmp(name, ".") != 0 && strcmp(name, "..") != 0 && (hidden_too || name[0] != '.');
}

static bool more_room(void) {
    int now = room ? 2 * room : 128;
    void *p;
    if ((p = realloc(items, (size_t)now * sizeof(*items))) == NULL) return false;
    items = p;
    if ((p = realloc(names, (size_t)now * sizeof(*names))) == NULL) return false;
    names = p;
    if ((p = realloc(icons, (size_t)now * sizeof(*icons))) == NULL) return false;
    icons = p;
    if ((p = realloc(notes, (size_t)now * sizeof(*notes))) == NULL) return false;
    notes = p;
    if ((p = realloc(marks, (size_t)now * sizeof(*marks))) == NULL) return false;
    marks = p;
    room = now;
    return true;
}

/* The words in a row's columns. */
static void write_note(struct item *it) {
    char when[24] = "", size[24] = "";
    struct tm t;
    time_t changed = (time_t)it->changed;
    if (changed && localtime_r(&changed, &t)) strftime(when, sizeof(when), "%d/%m/%Y %H:%M", &t);
    if (!it->folder) size_text(size, sizeof(size), it->size);
    if (columns < SORTS - 1) snprintf(it->note, sizeof(it->note), "%s", when);
    else snprintf(it->note, sizeof(it->note), "%s\t%s\t%s", when, it->kind, size);
}

/* `name` is from `dir`: a search also finds what is in the folders there. */
static void add_item(const char *name) {
    char path[PATH_MAX];
    struct stat st;
    if (!files_join(path, dir, name) || (stat(path, &st) < 0 && lstat(path, &st) < 0)) return;
    if (count == room && !more_room()) return;
    struct item *it = &items[count];
    *it = (struct item){ .name = strdup(name), .icon = icon_for_file(strrchr(path, '/') + 1, &st), .folder = S_ISDIR(st.st_mode),
                         .size = (uint64_t)st.st_size, .changed = (uint64_t)st.st_mtime };
    if (it->name == NULL) return;
    kind_text(it->kind, sizeof(it->kind), name, &st);
    write_note(it);
    count++;
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Add what is in the folder `under` ("": dir itself), and for a search also what is
   in its folders: that which has `words` in its name. Links are not followed. */
static void look_in(const char *under, const char *words, int depth, int64_t until) {
    static char path[PATH_MAX];                 /* only used between two calls */
    struct stat st;
    if (!files_join(path, dir, under)) return;
    DIR *d = opendir(under[0] ? path : dir);
    for (struct dirent *e; d && (e = readdir(d)) != NULL; ) {
        if (!shows(e->d_name)) continue;
        if (count == MOST || (words[0] && now_ms() > until)) {
            cut_more = true;
            break;
        }
        char *name = NULL;
        if (under[0] && asprintf(&name, "%s/%s", under, e->d_name) < 0) break;
        const char *from_dir = name ? name : e->d_name;
        if (words[0] == '\0' || strcasestr(e->d_name, words)) add_item(from_dir);
        if (words[0] && depth < DEEPEST && files_join(path, dir, from_dir) && lstat(path, &st) == 0 && S_ISDIR(st.st_mode) &&
            strcmp(path, "/proc") != 0 && strcmp(path, "/dev") != 0) look_in(from_dir, words, depth + 1, until);
        free(name);
    }
    if (d) closedir(d);
}

static int marked(void) {
    int n = 0;
    for (int i = 0; i < count; i++) n += marks[i];
    return n;
}

/* What the line at the bottom says, and which buttons mean something now. */
static void say(void) {
    char size[24], chosen[80] = "";
    uint64_t bytes = 0;
    int n = marked(), files = 0;
    for (int i = 0; i < count; i++) if (marks[i] && !items[i].folder) {
        bytes += items[i].size;
        files++;
    }
    size_text(size, sizeof(size), bytes);
    if (n > 0) snprintf(chosen, sizeof(chosen), "     %d item%s chosen%s%s", n, n == 1 ? "" : "s", files ? "   " : "", files ? size : "");
    snprintf(said, sizeof(said), "%d item%s%s%s%s", count, count == 1 ? "" : "s", ui_text(&search)[0] ? " found" : "",
             cut_more ? ". There are more, which do not show" : "", chosen);
    status.label = said;
    b_cut.disabled = b_copy.disabled = b_trash.disabled = restore.disabled = n == 0;
    b_rename.disabled = n != 1;
    empty.disabled = count == 0;
}

static const char *name_of(const char *path) {
    return strcmp(path, "/") == 0 ? "Computer" : strcmp(path, trash_dir()) == 0 ? "Trash" : strrchr(path, '/') + 1;
}

/* The same for a tab: as at the left. */
static const char *place_name(const char *path) {
    const char *home = getenv("HOME");
    return home && strcmp(path, home) == 0 ? "Home" : name_of(path);
}

/* The details at the right are about what is chosen, or about the folder. */
static void show_pane(void) {
    char path[PATH_MAX];
    int n = marked(), one = -1;
    if (pane.hidden || dir[0] == '\0') return;
    for (int i = 0; i < count && n == 1; i++) if (marks[i]) one = i;
    if (one < 0 || !files_join(path, dir, items[one].name)) strcpy(path, dir);
    pane_show(path, one < 0 ? place_name(dir) : NULL, n);
}

/* Something else is chosen. */
static void chosen_changed(void) {
    struct ui_widget *const about[] = { &status, &b_cut, &b_copy, &b_rename, &b_trash, &restore, &pane };
    say();
    show_pane();
    for (size_t i = 0; i < sizeof(about) / sizeof(about[0]); i++) ui_redraw(&ui, about[i]);
}

/* No name is changed any more. */
static void stop_renaming(void) {
    if (renaming < 0) return;
    renaming = -1;
    name_box.hidden = true;
    if (ui.focus >= 0 && ui.widgets[ui.focus] == &name_box) ui_focus(&ui, &list);
}

/* Read the folder again. What was chosen stays chosen, by name; `choose` is
   chosen instead if it is not NULL. */
static void read_folder(const char *choose) {
    stop_renaming();                            /* its number may be another one's now */
    int was = count, top = list.top;
    char **chosen = calloc((size_t)was + 1, sizeof(*chosen));
    for (int i = 0, n = 0; i < was; i++) {
        if (chosen && marks[i]) chosen[n++] = items[i].name;
        else free(items[i].name);
    }
    count = 0;
    cut_more = false;
    look_in("", ui_text(&search), 0, now_ms() + SEARCH_MS);
    if (count > 0) qsort(items, (size_t)count, sizeof(*items), compare);
    int first = -1;
    for (int i = 0; i < count; i++) {
        names[i] = items[i].name;
        icons[i] = items[i].icon;
        notes[i] = items[i].note;
        marks[i] = false;
        for (int n = 0; chosen && !choose && chosen[n]; n++) if (strcmp(chosen[n], names[i]) == 0) marks[i] = true;
        if (choose && strcmp(choose, names[i]) == 0) marks[i] = true;
        if (marks[i] && first < 0) first = i;
    }
    for (int n = 0; chosen && chosen[n]; n++) free(chosen[n]);
    free(chosen);
    ui_icons_set(&list, names, icons, columns ? notes : NULL, marks, count);
    list.top = top;
    if (choose && first >= 0) ui_choose(&list, first);
    else if (list.top >= count) list.top = 0;
    list.selected = list.anchor = first;
    seen = files_look(dir);
    say();
    show_pane();
}

/* ---- The places at the left ---------------------------------------------------------------- */

static void add_place(const char *label, const char *path, const char *icon) {
    if (place_count == PLACES || strlen(path) >= sizeof(places[0].path)) return;
    struct place *p = &places[place_count];
    snprintf(p->label, sizeof(p->label), "%s", label);
    snprintf(p->path, sizeof(p->path), "%s", path);
    p->icon = icon;
    place_names[place_count] = p->label;
    place_icons[place_count++] = p->icon;
}

/* Did a disk come or go, such as a stick? /proc/mounts also counts what is in
   use, so only what the lines begin with matters. */
static bool disks_changed(void) {
    static uint64_t before;
    uint64_t now = 14695981039346656037u;       /* FNV-1a */
    char line[300];
    FILE *f = fopen("/proc/mounts", "re");
    while (f && fgets(line, sizeof(line), f)) {
        for (const char *p = line; *p && *p != ',' && *p != ')'; p++) now = (now ^ (unsigned char)*p) * 1099511628211u;
    }
    if (f) fclose(f);
    bool changed = now != before;
    before = now;
    return changed;
}

static void find_places(void) {
    static const struct { const char *name, *icon; } own[] = {
        { "Desktop", "place-desktop" }, { "Documents", "place-documents" }, { "Downloads", "place-downloads" },
        { "Music", "place-music" }, { "Pictures", "place-pictures" },
    };
    const char *home = getenv("HOME");
    char path[PATH_MAX], line[300], *save;
    struct stat st;
    int was = side.selected;
    place_count = 0;
    if (home && home[0] == '/') {
        add_place("Home", home, "place-home");
        for (size_t i = 0; i < sizeof(own) / sizeof(own[0]); i++) {
            if (files_join(path, home, own[i].name) && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) add_place(own[i].name, path, own[i].icon);
        }
    }
    if (trash_dir()[0]) add_place("Trash", trash_dir(), "place-trash");
    add_place("Computer", "/", "place-computer");
    /* Other disks: "  /mnt/usb  (ext2 on usb0p1)" */
    FILE *f = fopen("/proc/mounts", "re");
    while (f && fgets(line, sizeof(line), f)) {
        const char *at = strtok_r(line, " \n", &save), *type = strtok_r(NULL, " (\n", &save);
        if (at == NULL || type == NULL || strcmp(at, "/") == 0) continue;
        if (strcmp(type, "ext2") != 0 && strncasecmp(type, "fat", 3) != 0) continue;
        add_place(strrchr(at, '/')[1] ? strrchr(at, '/') + 1 : at, at, "place-disk");
    }
    if (f) fclose(f);
    ui_icons_set(&side, place_names, place_icons, NULL, NULL, place_count);
    side.selected = was < place_count ? was : -1;
}

/* The place we are in: the nearest one above. */
static void show_place(void) {
    size_t best = 0;
    side.selected = -1;
    for (int i = 0; i < place_count; i++) {
        size_t n = strlen(places[i].path);
        bool here = strcmp(places[i].path, "/") == 0 || (strncmp(dir, places[i].path, n) == 0 && (dir[n] == '/' || dir[n] == '\0'));
        if (!here || n < best) continue;
        best = n;
        side.selected = i;
    }
}

/* ---- Going somewhere ----------------------------------------------------------------------- */

static void show_tabs(void) {
    const char *titles[TABS_MOST];
    for (int i = 0; i < tab_count; i++) titles[i] = place_name(i == now ? dir : tabs[i].trail[tabs[i].at]);
    tabs_show(titles, tab_count, now);
    /* One from another window can be let go anywhere; ours only between the others. */
    tab_strip.drops = tab_dragged || tab_count < TABS_MOST ? DRAG_TAB : 0;
    tab_strip.drop_anywhere = !tab_dragged;
}

/* The address, as names to click on: from the user's home, or else from the place
   we are in. */
static void show_crumbs(void) {
    const char *home = getenv("HOME");
    size_t n = home ? strlen(home) : 0;
    int from = side.selected;
    if (n > 1 && strncmp(dir, home, n) == 0 && (dir[n] == '/' || dir[n] == '\0') && strcmp(dir, trash_dir()) != 0) {
        for (int i = 0; i < place_count; i++) if (strcmp(places[i].path, home) == 0) from = i;
    }
    if (from < 0) crumbs_show(dir, 1, "Computer", "place-computer");
    else crumbs_show(dir, strlen(places[from].path), places[from].label, places[from].icon);
}

/* The address as text, to type another one; or not any more. */
static void edit_address(bool edit) {
    where.hidden = !edit;
    crumbs.hidden = edit;
    ui_text_set(&where, dir);
    ui_text_select(&where, 0, (int)strlen(dir));
    ui_focus(&ui, edit ? &where : &list);
    ui_draw(&ui);
}

static void place(void);

static void show_dir(const char *choose) {
    static char find[80];
    char title[64];
    bool trash = strcmp(dir, trash_dir()) == 0;
    for (int i = 0; i < count; i++) marks[i] = false;       /* of the folder before */
    list.top = 0;
    ui_text_set(&search, "");
    read_folder(choose);
    find_places();
    show_place();
    where.hidden = true;
    crumbs.hidden = false;
    show_crumbs();
    show_tabs();
    snprintf(title, sizeof(title), "%s", name_of(dir));
    snprintf(find, sizeof(find), "Search %.60s", place_name(dir));
    search.label = find;
    back.disabled = tabs[now].at == 0;
    forward.disabled = tabs[now].at == tabs[now].end;
    up.disabled = strcmp(dir, "/") == 0;
    window_title(ui.window, title);
    if (trash == empty.hidden) place();             /* the trash has other buttons */
    ui_draw(&ui);
}

/* Is it a folder we can look into? Its real path goes in `real`. */
static bool can_go(const char *path, char *real) {
    char text[300];
    DIR *d = realpath(path, real) ? opendir(real) : NULL;
    if (d) {
        closedir(d);
        return true;
    }
    snprintf(text, sizeof(text), "%.200s: %s.", path, strerror(errno));
    dialog_message(&ui, "Not opened", text);
    return false;
}

static void go_to(const char *path, const char *choose) {
    char real[PATH_MAX], *copy;
    struct tab *t = &tabs[now];
    if (!can_go(path, real) || (copy = strdup(real)) == NULL) return;
    if (dir[0] && strcmp(real, dir) != 0) {
        if (t->at == HISTORY - 1) {             /* the oldest is forgotten */
            free(t->trail[0]);
            memmove(&t->trail[0], &t->trail[1], sizeof(t->trail) - sizeof(t->trail[0]));
            t->trail[t->at--] = NULL;
        }
        t->end = ++t->at;
    }
    free(t->trail[t->at]);
    t->trail[t->at] = copy;
    strcpy(dir, real);
    show_dir(choose);
}

static void go_along(int by) {
    char real[PATH_MAX];
    struct tab *t = &tabs[now];
    int to = t->at + by;
    if (to < 0 || to > t->end || !can_go(t->trail[to], real)) return;
    t->at = to;
    strcpy(dir, real);
    show_dir(NULL);
}

/* Go to the folder, or if it has gone to the nearest one above. */
static void go_near(const char *path) {
    char above[PATH_MAX];
    strcpy(above, path);
    while (access(above, F_OK) < 0) {
        char *slash = strrchr(above, '/');
        slash[slash == above] = '\0';
    }
    go_to(above, NULL);
}

/* ---- Tabs ------------------------------------------------------------------------------------ */

static void leave_tab(void) {
    free(tabs[now].chosen);
    tabs[now].chosen = list.selected >= 0 && marks[list.selected] ? strdup(items[list.selected].name) : NULL;
}

/* Show tab `i`, wherever `dir` was until now. */
static void enter_tab(int i) {
    now = i;
    strcpy(dir, tabs[i].trail[tabs[i].at]);
    if (access(dir, F_OK) < 0) go_near(dir);
    else show_dir(tabs[i].chosen);
}

static void choose_tab(int i) {
    if (i == now || i < 0 || i >= tab_count) return;
    leave_tab();
    enter_tab(i);
}

static void new_tab(const char *path) {
    char real[PATH_MAX], *copy;
    if (tab_count == TABS_MOST || !can_go(path, real) || (copy = strdup(real)) == NULL) return;
    leave_tab();
    tabs[tab_count] = (struct tab){ .trail = { copy } };
    enter_tab(tab_count++);
}

static void close_tab(int i) {
    for (int n = 0; n < HISTORY; n++) free(tabs[i].trail[n]);
    free(tabs[i].chosen);
    memmove(&tabs[i], &tabs[i + 1], (size_t)(tab_count - i - 1) * sizeof(tabs[0]));
    tabs[--tab_count] = (struct tab){ 0 };
    done = tab_count == 0;
    if (done) return;
    if (i == now) {
        enter_tab(i < tab_count ? i : tab_count - 1);
        return;
    }
    if (i < now) now--;
    show_tabs();
    ui_redraw(&ui, &tab_strip);
}

/* Another window's tab, which was dragged here, becomes number `i`. */
static void insert_tab(const struct tab *t, int i) {
    leave_tab();
    memmove(&tabs[i + 1], &tabs[i], (size_t)(tab_count - i) * sizeof(tabs[0]));
    tabs[i] = *t;
    tab_count++;
    enter_tab(i);
}

/* A tab as text, for a drag: where in its history it is, and that, a folder on each line. */
static char *tab_text(const struct tab *t) {
    size_t size = 16, used;
    for (int n = 0; n <= t->end; n++) size += strlen(t->trail[n]) + 1;
    char *text = malloc(size);
    if (text == NULL) return NULL;
    used = (size_t)snprintf(text, size, "%d\n", t->at);
    for (int n = 0; n <= t->end; n++) used += (size_t)snprintf(text + used, size - used, "%s\n", t->trail[n]);
    return text;
}

/* The other way. It may come from any program: false if it is no tab. */
static bool tab_from(char *text, struct tab *t) {
    char *save, *line = strtok_r(text, "\n", &save);
    int at = line ? atoi(line) : -1, n = 0;
    *t = (struct tab){ 0 };
    while ((line = strtok_r(NULL, "\n", &save)) != NULL && n < HISTORY) {
        if (line[0] != '/' || strlen(line) >= PATH_MAX || (t->trail[n] = strdup(line)) == NULL) break;
        n++;
    }
    t->at = at;
    t->end = n - 1;
    if (line == NULL && at >= 0 && at < n) return true;
    while (n > 0) free(t->trail[--n]);
    return false;
}

static void drag_tab(int x) {
    bool close;
    int i = tabs_at(x, &close);
    if (i < 0 || i >= tab_count) return;
    choose_tab(i);
    char *text = tab_text(&tabs[now]);
    tab_dragged = text && drag_start(ui.window, DRAG_TAB, text, strlen(text), place_name(dir)) == 0;
    free(text);
    show_tabs();
}

/* One of ours gets another place, or another window's comes here: it closes it there. */
static void drop_tab(const struct ui_action *a) {
    struct tab t;
    int to = a->y < tab_strip.h ? tabs_drop_at(a->x) : tab_count;
    char *text = drag_take(ui.window, NULL);
    if (tab_dragged) {
        tab_dragged = false;
        if (to > now) to--;
        t = tabs[now];
        memmove(&tabs[now], &tabs[now + 1], (size_t)(tab_count - now - 1) * sizeof(tabs[0]));
        memmove(&tabs[to + 1], &tabs[to], (size_t)(tab_count - to - 1) * sizeof(tabs[0]));
        tabs[to] = t;
        now = to;
        show_tabs();
        ui_redraw(&ui, &tab_strip);
    } else if (text && tab_count < TABS_MOST && tab_from(text, &t)) {
        insert_tab(&t, to);
    }
    free(text);
}

/* The drag of our tab ended somewhere else. Beside every window of ours it gets one of
   its own, unless it has that already. */
static void tab_drag_ended(bool taken, bool let_go) {
    if (!tab_dragged) return;
    tab_dragged = false;
    if (!taken && let_go && tab_count > 1) {
        open_window(dir);
        taken = true;
    }
    if (taken) close_tab(now);
    if (!done) show_tabs();
}

static void go_up(void) {
    char above[PATH_MAX], from[PATH_MAX];
    if (strcmp(dir, "/") == 0) return;
    strcpy(above, dir);
    char *slash = strrchr(above, '/');
    strcpy(from, slash + 1);
    slash[slash == above] = '\0';
    go_to(above, from);
}

/* ---- Doing something with files --------------------------------------------------------------- */

/* Is it in a folder that is chosen too? What a search finds can be. */
static bool goes_along(int item) {
    for (int i = 0; i < count && strchr(items[item].name, '/'); i++) {
        size_t n = strlen(items[i].name);
        if (marks[i] && items[i].folder && strncmp(items[i].name, items[item].name, n) == 0 && items[item].name[n] == '/') return true;
    }
    return false;
}

/* The chosen ones' paths: `*n` of them. free_paths them. */
static char **chosen_paths(int *n) {
    char path[PATH_MAX], **paths = calloc((size_t)count + 1, sizeof(*paths));
    *n = 0;
    for (int i = 0; paths && i < count; i++) {
        if (!marks[i] || goes_along(i) || !files_join(path, dir, items[i].name) || (paths[*n] = strdup(path)) == NULL) continue;
        ++*n;
    }
    return paths;
}

static void free_paths(char **paths) {
    for (int i = 0; paths && paths[i]; i++) free(paths[i]);
    free(paths);
}

/* The other way: from text with a path on each line. */
static char **paths_from(const char *text, int *n) {
    size_t lines = 1;
    *n = 0;
    for (const char *p = text; *p; p++) lines += *p == '\n';
    char **paths = calloc(lines + 1, sizeof(*paths));
    for (const char *p = text; paths && *p; ) {
        size_t length = strcspn(p, "\n");
        if (length > 1 && p[0] == '/' && length < PATH_MAX && (paths[*n] = strndup(p, length)) != NULL) {
            if (access(paths[*n], F_OK) == 0) ++*n;
            else {
                free(paths[*n]);
                paths[*n] = NULL;
            }
        }
        p += length + (p[length] == '\n');
    }
    return paths;
}

/* Each on a line, for the clipboard and for a drag. */
static char *lines_of(char *const *paths) {
    size_t size = 1, used = 0;
    for (int i = 0; paths && paths[i]; i++) size += strlen(paths[i]) + 1;
    char *text = malloc(size);
    if (text == NULL) return NULL;
    text[0] = '\0';
    for (int i = 0; paths && paths[i]; i++) used += (size_t)snprintf(text + used, size - used, "%s\n", paths[i]);
    return text;
}

static void refresh(const char *choose) {
    read_folder(choose);
    ui_draw(&ui);
}

/* Their paths as text, in quotes: for a terminal or a letter, not to paste files. */
static void copy_paths(void) {
    int n;
    size_t size = 1, used = 0;
    char **paths = chosen_paths(&n);
    for (int i = 0; i < n; i++) size += strlen(paths[i]) + 3;
    char *text = malloc(size);
    for (int i = 0; text && i < n; i++) used += (size_t)snprintf(text + used, size - used, "%s\"%s\"", i ? "\n" : "", paths[i]);
    if (n > 0 && text) clipboard_copy(ui.window, text, used);
    free(text);
    free_paths(paths);
}

static void take(bool moving) {
    int n;
    char **paths = chosen_paths(&n), *text = lines_of(paths);
    if (n > 0 && text && (moving ? clipboard_cut : clipboard_copy)(ui.window, text, strlen(text)) == 0) {
        snprintf(said, sizeof(said), "%d item%s %s", n, n == 1 ? "" : "s", moving ? "to move: paste them somewhere" : "copied");
        ui_redraw(&ui, &status);
    }
    free(text);
    free_paths(paths);
}

static void transfer(const char *text, const char *to, bool move) {
    int n;
    char **paths = paths_from(text, &n);
    if (n > 0) job_transfer(&ui, paths, n, to, move);
    free_paths(paths);
    refresh(NULL);
}

/* `move`: they were cut, here or in another window. */
static void paste(bool move) {
    char *text = clipboard_take(ui.window, NULL);
    if (text == NULL) return;
    transfer(text, dir, move);
    free(text);
}

static void delete_for_ever(char *const *paths, int n) {
    char text[400];
    struct stat st;
    if (n == 1) snprintf(text, sizeof(text), "\"%.250s\" will be gone for ever.", strrchr(paths[0], '/') + 1);
    else snprintf(text, sizeof(text), "These %d items will be gone for ever.", n);
    if (n == 0 || !dialog_confirm(&ui, "Delete for ever?", text, "Delete")) return;
    job_delete(&ui, paths, n);
    for (int i = 0; i < n && strcmp(dir, trash_dir()) == 0; i++) if (lstat(paths[i], &st) < 0) trash_forget(paths[i]);
}

/* To the trash; or for ever what is there already, or cannot go there. */
static void remove_chosen(bool for_ever) {
    int n, left = 0;
    char **paths = chosen_paths(&n);
    bool *stayed = calloc((size_t)n + 1, sizeof(*stayed));
    if (n > 0 && stayed && (for_ever || in_trash(dir))) {
        delete_for_ever(paths, n);
    } else if (n > 0 && stayed && !trash_put(paths, n, stayed, &left)) {
        int kept = 0;
        for (int i = 0; i < n; i++) {           /* those that are left, to the front */
            char *path = paths[i];
            if (!stayed[i]) continue;
            paths[i] = paths[kept];
            paths[kept++] = path;
        }
        /* Their folder may not let us change it: then neither way works. */
        if (access(dir, W_OK) < 0) dialog_message(&ui, "Not deleted", "You may not change this folder.");
        else delete_for_ever(paths, left);
    }
    free(stayed);
    free_paths(paths);
    refresh(NULL);
}

static void restore_chosen(void) {
    int n, error = 0;
    char **paths = chosen_paths(&n), text[300];
    for (int i = 0; i < n && error == 0; i++) {
        error = trash_restore(paths[i]);
        if (error) snprintf(text, sizeof(text), "%.200s: %s.", strrchr(paths[i], '/') + 1, strerror(error));
    }
    if (error) dialog_message(&ui, "Not put back", text);
    free_paths(paths);
    refresh(NULL);
}

static void select_all(void) {
    for (int i = 0; i < count; i++) marks[i] = true;
    if (list.selected < 0 && count > 0) list.selected = list.anchor = 0;
    chosen_changed();
    ui_draw(&ui);
}

/* ---- A new name, typed over the old one ---- */

/* A search also shows what is in other folders: only the last part is its name. */
static const char *own_name(int item) {
    const char *slash = strrchr(items[item].name, '/');
    return slash ? slash + 1 : items[item].name;
}

/* The box is where the name is, and among rows as wide as what is typed needs. */
static void place_name_box(void) {
    int x, y, w, h, text;
    if (renaming < 0) return;
    name_box.hidden = !ui_icons_name(&list, renaming, &x, &y, &w, &h, &text);
    if (name_box.hidden) return;
    if (list.view == UI_VIEW_GRID) {
        ui_place(&name_box, x - 4, y, w + 8, h + 2);
        return;
    }
    int wide = font_width(ui_text(&name_box), theme()->text_size) + 30;
    if (wide < 130) wide = 130;
    ui_place(&name_box, x - 6, y + 1, wide < w + 6 ? wide : w + 6, h - 2);
}

static void edit_name(int item, const char *text) {
    renaming = item;
    ui_text_set(&name_box, text);
    name_box.hidden = false;
    place_name_box();
    ui_focus(&ui, &name_box);
}

/* What is before the ending is selected, so that typing leaves the kind of a file as it is. */
static void start_rename(void) {
    int i = list.selected;
    if (i < 0 || marked() != 1 || !marks[i] || strcmp(dir, trash_dir()) == 0) return;    /* what is there is known by its name */
    const char *old = own_name(i), *dot = items[i].folder ? NULL : strrchr(old, '.');
    if (strlen(old) >= UI_TEXT_MAX) return;
    ui_choose(&list, i);                        /* in view */
    edit_name(i, old);
    ui_text_select(&name_box, 0, (int)(dot && dot > old ? dot - old : (ptrdiff_t)strlen(old)));
    ui_draw(&ui);
}

/* The new name counts, or (Esc) not. `stay`: if it cannot have that name, it can be typed again. */
static void end_rename(bool save, bool stay) {
    char name[UI_TEXT_MAX], from[PATH_MAX], to[PATH_MAX];
    struct stat st;
    int i = renaming;
    if (i < 0) return;
    strcpy(name, ui_text(&name_box));
    stop_renaming();
    ui_draw(&ui);
    const char *old = own_name(i), *problem = NULL;
    if (!save || name[0] == '\0' || strcmp(name, old) == 0 || !files_join(from, dir, items[i].name)) return;
    int before = (int)(strlen(from) - strlen(old));
    if (strchr(name, '/') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) problem = "A name has no '/', and is not \".\" or \"..\".";
    else if (snprintf(to, sizeof(to), "%.*s%s", before, from, name) >= (int)sizeof(to)) problem = strerror(ENAMETOOLONG);
    else if (lstat(to, &st) == 0) problem = "There is something with that name already.";
    else if (rename(from, to) < 0) problem = strerror(errno);
    if (problem == NULL) {                      /* the click that ended this may have chosen another one */
        refresh(marks[i] && marked() == 1 ? to + strlen(dir) + (dir[1] != '\0') : NULL);
        return;
    }
    dialog_message(&ui, "Not renamed", problem);
    if (stay) edit_name(i, name);
    ui_draw(&ui);
}

/* It is there at once, with a name that is free, and then gets the one that is typed. */
static void make_new(bool folder) {
    char path[PATH_MAX];
    int fd = -1;
    bool ok = files_free_name(path, dir, folder ? "New folder" : "New text file.txt") &&
              (folder ? mkdir(path, 0777) : (fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666))) >= 0;
    if (!ok) dialog_message(&ui, folder ? "New folder" : "New text file", strerror(errno));
    if (fd >= 0) close(fd);
    if (ui_text(&search)[0]) ui_text_set(&search, "");      /* it would not show */
    refresh(ok ? strrchr(path, '/') + 1 : NULL);
    if (ok) start_rename();
}

/* Was the mouse button on the name of the only chosen item, and not only to get to this window?
   (After its press: ui_icons_press has not chosen another one.) */
static bool on_chosen_name(void) {
    int x, y, w, h, text;
    return marked() == 1 && ui.press_x >= 0 && ui_icons_name(&list, list.selected, &x, &y, &w, &h, &text) &&
           now_ms() - ui.keys_since_ms > AGAIN_MS && ui.press_y >= y && ui.press_y < y + h && ui.press_x >= x &&
           ui.press_x < x + w && (list.view == UI_VIEW_GRID || ui.press_x < x + text + 8);
}

static void show_properties(void) {
    int n, files;
    uint64_t bytes;
    char **paths = chosen_paths(&n), text[700], size[24], when[40] = "", *here[] = { dir, NULL };
    char *const *what = n > 0 ? paths : here;
    struct stat st;
    struct tm t;
    if (paths && job_measure(&ui, what, n > 0 ? n : 1, &bytes, &files)) {
        size_text(size, sizeof(size), bytes);
        if (n > 1) {
            snprintf(text, sizeof(text), "%d items\nSize: %s in %d files", n, size, files);
        } else if (lstat(what[0], &st) == 0) {
            time_t changed = (time_t)st.st_mtime;
            const struct passwd *owner = getpwuid(st.st_uid);
            if (localtime_r(&changed, &t)) strftime(when, sizeof(when), "%A %d %B %Y, %H:%M", &t);
            char mode[10] = "rwxrwxrwx", many[40] = "";
            for (int i = 0; i < 9; i++) if (!(st.st_mode & (0400u >> i))) mode[i] = '-';
            if (S_ISDIR(st.st_mode)) snprintf(many, sizeof(many), " in %d files", files);
            snprintf(text, sizeof(text), "%.250s\nSize: %s%s\nChanged: %s\nOwner: %s\nAccess: %s", what[0], size, many, when,
                     owner ? owner->pw_name : "?", mode);
        } else {
            snprintf(text, sizeof(text), "%s", strerror(errno));
        }
        dialog_message(&ui, "Properties", text);
    }
    free_paths(paths);
}

static void open_chosen(void) {
    char path[PATH_MAX];
    int i = list.selected;
    if (i < 0 || i >= count || !files_join(path, dir, items[i].name)) return;
    if (items[i].folder) go_to(path, NULL);
    else open_path(&ui, path);
}

/* ---- Menus ------------------------------------------------------------------------------------ */

static struct ui_menu menu, beside[3];  /* the open one, and what its items open */
static struct app_info openers[UI_MENU_ITEMS];
static int over_place;                  /* the place at the left that the menu is about */

static int add_to(struct ui_menu *m, const char *text, int id, const char *icon, const char *keys) {
    if (m->count == UI_MENU_ITEMS) return 0;
    m->items[m->count] = text;
    m->ids[m->count] = id;
    m->icons[m->count] = icon;
    m->keys[m->count] = keys;
    return m->count++;
}

static void menu_add(const char *text, int id, const char *icon, const char *keys) {
    add_to(&menu, text, id, icon, keys);
}

static void menu_line(void) {           /* before the next one */
    if (menu.count > 0 && menu.count < UI_MENU_ITEMS) menu.lines[menu.count] = true;
}

static void menu_beside(const char *text, const char *icon, const struct ui_menu *sub) {
    int i = add_to(&menu, text, 0, icon, NULL);
    menu.subs[i] = sub;
}

static void tick_to(struct ui_menu *m, const char *text, int id, bool on) {
    int i = add_to(m, text, id, NULL, NULL);
    m->ticks[i] = on;
}

static struct ui_menu new_menu(void) {
    return (struct ui_menu){ .title = "", .roomy = true };
}

static void sort_to(struct ui_menu *m) {
    *m = new_menu();
    for (int i = 0; i < SORTS; i++) tick_to(m, sort_names[i], BY + i, order == i);
    m->lines[m->count] = true;
    tick_to(m, "Ascending", UPWARDS, !backwards);
    tick_to(m, "Descending", DOWNWARDS, backwards);
}

static void view_to(struct ui_menu *m) {
    *m = new_menu();
    tick_to(m, "Large icons", AS_ICONS, list.view == UI_VIEW_GRID);
    tick_to(m, "Details", AS_ROWS, list.view == UI_VIEW_ROWS);
    m->lines[m->count] = true;
    tick_to(m, "Details pane", PANE, pane_on);
    tick_to(m, "Hidden files", HIDDEN, hidden_too);
}

static void new_to(struct ui_menu *m) {
    *m = new_menu();
    add_to(m, "Folder", NEW_FOLDER, "folder", "Ctrl+N");
    add_to(m, "Text file", NEW_FILE, "file-text", NULL);
}

static bool always;                     /* the app that is picked opens every file of this kind */

/* The apps that open what is chosen. The last line shows them again, to pick one for
   every such file from now on. */
static void open_with_to(struct ui_menu *m, bool for_always) {
    static char line[80];           /* the menu keeps no copy */
    char path[PATH_MAX], kind[APP_KIND_MAX];
    struct app_info chosen;
    int installed, i = list.selected;
    *m = new_menu();
    if (i < 0 || !files_join(path, dir, items[i].name)) return;
    struct app_info *all = apps_installed(&installed);
    always = for_always;
    for (int a = 0; a < installed && m->count < UI_MENU_ITEMS - 1; a++) {
        if (apps_opens(&all[a], path) == 0) continue;
        openers[m->count] = all[a];
        add_to(m, openers[m->count].title, WITH + m->count, openers[m->count].name, NULL);
    }
    free(all);
    apps_kind(path, kind);
    if (m->count > 0 && kind[0] && !always) {
        bool text = strcmp(kind, "text") == 0, have = apps_chosen(kind, &chosen);
        const char *what = text ? "other text" : kind;
        if (have) snprintf(line, sizeof(line), "%s: always %s. Change...", what, chosen.title);
        else snprintf(line, sizeof(line), "%s: always with...", what);
        m->lines[m->count] = true;
        add_to(m, line, ALWAYS_WITH, NULL, NULL);
    }
    if (m->count == 0) m->dim[add_to(m, "No app opens this", 0, NULL, NULL)] = true;
}

/* For what is chosen: one of them is `item`. */
static void menu_for_item(int item) {
    int n = marked();
    if (strcmp(dir, trash_dir()) == 0) {
        menu_add("Put back", RESTORE, "do-back", NULL);
        menu_add("Delete for ever...", DELETE, "place-trash", "Delete");
        menu_line();
        menu_add("Properties", PROPERTIES, "do-properties", "Alt+Enter");
        return;
    }
    menu.strip = 4;
    menu_add("Cut", CUT, "do-cut", NULL);
    menu_add("Copy", COPY, "do-copy", NULL);
    menu_add("Rename", RENAME, "do-rename", NULL);
    menu_add("Delete", TRASH, "place-trash", NULL);
    menu.dim[2] = n != 1;
    if (n == 1) menu_add("Open", OPEN, "do-open", "Enter");
    if (n == 1 && items[item].folder) {
        menu_add("Open in a new tab", NEW_TAB, "do-tab", NULL);
        menu_add("Open in a new window", NEW_WINDOW, "do-window", NULL);
    } else if (n == 1) {
        open_with_to(&beside[0], false);
        menu_beside("Open with", "apps", &beside[0]);
    }
    menu_line();
    menu_add("Copy as path", COPY_PATH, "do-path", "Ctrl+Shift+C");
    if (n == 1 && items[item].folder) menu_add("Open a terminal here", TERMINAL, "terminal", NULL);
    menu_line();
    menu_add("Delete for ever...", DELETE, "place-trash", "Shift+Delete");
    menu_add("Properties", PROPERTIES, "do-properties", "Alt+Enter");
}

/* For the folder that shows. */
static void menu_for_folder(void) {
    bool trash = strcmp(dir, trash_dir()) == 0;
    view_to(&beside[0]);
    sort_to(&beside[1]);
    new_to(&beside[2]);
    menu_beside("View", "view-grid", &beside[0]);
    menu_beside("Sort by", "do-sort", &beside[1]);
    menu_add("Refresh", REFRESH, "do-refresh", "F5");
    menu_line();
    if (trash) {
        menu.dim[menu.count] = count == 0;
        menu_add("Empty the trash...", EMPTY_TRASH, "place-trash", NULL);
    } else {
        menu_add("Paste", PASTE, "do-paste", "Ctrl+V");
        menu_beside("New", "do-new", &beside[2]);
    }
    menu_add("Select all", SELECT_ALL, "do-all", "Ctrl+A");
    menu_line();
    if (!trash) menu_add("Open a terminal here", TERMINAL, "terminal", NULL);
    menu_add("Properties", PROPERTIES, "do-properties", "Alt+Enter");
}

static void show_menu(int item) {
    menu = new_menu();
    if (item >= 0) menu_for_item(item);
    else menu_for_folder();
    ui_popup(&ui, &menu);
}

/* For a place at the left, which is not gone to by that. */
static void show_place_menu(int i) {
    show_place();
    if (i < 0) {
        ui_redraw(&ui, &side);
        return;
    }
    over_place = i;
    menu = new_menu();
    menu_add("Open", PLACE_OPEN, "do-open", NULL);
    menu_add("Open in a new tab", PLACE_TAB, "do-tab", NULL);
    menu_add("Open in a new window", PLACE_WINDOW, "do-window", NULL);
    ui_popup(&ui, &menu);
}

/* A button of the bar that has a menu. False: it has none. */
static bool show_button_menu(const struct ui_widget *w) {
    menu = new_menu();
    if (w == &add) new_to(&menu);
    else if (w == &sort) sort_to(&menu);
    else if (w == &view) view_to(&menu);
    else if (w == &more) {
        bool trash = strcmp(dir, trash_dir()) == 0;
        menu_add("New tab", NEW_TAB, "do-tab", "Ctrl+T");
        menu_add("New window", NEW_WINDOW, "do-window", NULL);
        menu_line();
        menu_add("Select all", SELECT_ALL, "do-all", "Ctrl+A");
        menu.dim[menu.count] = marked() == 0;
        menu_add("Copy as path", COPY_PATH, "do-path", "Ctrl+Shift+C");
        menu_line();
        if (!trash) menu_add("Open a terminal here", TERMINAL, "terminal", NULL);
        menu_add("Properties", PROPERTIES, "do-properties", "Alt+Enter");
    } else {
        return false;
    }
    ui_popup_under(&ui, &menu, w);
    return true;
}

/* ---- How it looks, which the next window remembers --------------------------------------------- */

static void set_view(enum ui_view how) {
    list.view = how;
    app_setting_set("view", how == UI_VIEW_GRID ? "icons" : "details");
    place();
}

static void set_pane(bool on) {
    pane_on = on;
    app_setting_set("pane", on ? "on" : "off");
    place();
}

static void set_hidden(bool on) {
    hidden_too = on;
    app_setting_set("hidden", on ? "on" : "off");
    refresh(NULL);
}

static void read_settings(void) {
    char value[APP_SETTING_MAX];
    if (app_setting_get("view", value, sizeof(value)) && strcmp(value, "icons") == 0) list.view = UI_VIEW_GRID;
    pane_on = app_setting_get("pane", value, sizeof(value)) && strcmp(value, "on") == 0;
    hidden_too = app_setting_get("hidden", value, sizeof(value)) && strcmp(value, "on") == 0;
}

/* The same again turns it around. */
static void sort_by(int by) {
    if (by == order) backwards = !backwards;
    else backwards = by == SORT_DATE || by == SORT_SIZE;
    order = by;
    refresh(NULL);
}

/* The chosen folder, or the one that shows. */
static const char *folder_meant(char *path) {
    int i = list.selected;
    if (marked() == 1 && i >= 0 && items[i].folder && files_join(path, dir, items[i].name)) return path;
    return dir;
}

static void do_it(int id) {
    char path[PATH_MAX];
    switch (id) {
    case OPEN:        open_chosen(); break;
    case ALWAYS_WITH:                           /* the same apps again, in the same place */
        open_with_to(&menu, true);
        ui_popup(&ui, &menu);
        break;
    case NEW_WINDOW:  open_window(folder_meant(path)); break;
    case NEW_TAB:     new_tab(folder_meant(path)); break;
    case PLACE_OPEN:  go_to(places[over_place].path, NULL); break;
    case PLACE_TAB:   new_tab(places[over_place].path); break;
    case PLACE_WINDOW: open_window(places[over_place].path); break;
    case COPY_PATH:   copy_paths(); break;
    case REFRESH:     refresh(NULL); break;
    case AS_ICONS:    set_view(UI_VIEW_GRID); break;
    case AS_ROWS:     set_view(UI_VIEW_ROWS); break;
    case PANE:        set_pane(!pane_on); break;
    case CUT:         take(true); break;
    case COPY:        take(false); break;
    case PASTE:       clipboard_ask(ui.window); break;      /* UI_PASTED comes */
    case RENAME:      start_rename(); break;
    case TRASH:       remove_chosen(false); break;
    case DELETE:      remove_chosen(true); break;
    case PROPERTIES:  show_properties(); break;
    case NEW_FOLDER:  make_new(true); break;
    case NEW_FILE:    make_new(false); break;
    case SELECT_ALL:  select_all(); break;
    case TERMINAL:    open_terminal(folder_meant(path)); break;
    case RESTORE:     restore_chosen(); break;
    case EMPTY_TRASH:
        ui_text_set(&search, "");               /* all of it, not only what a search found */
        read_folder(NULL);
        select_all();
        remove_chosen(true);
        break;
    case HIDDEN:      set_hidden(!hidden_too); break;
    case UPWARDS: case DOWNWARDS:
        backwards = id == DOWNWARDS;
        refresh(NULL);
        break;
    case BY + SORT_NAME: case BY + SORT_DATE: case BY + SORT_KIND: case BY + SORT_SIZE:
        if (order != id - BY) sort_by(id - BY);
        break;
    default:
        if (id >= WITH && id < WITH + UI_MENU_ITEMS && list.selected >= 0 && files_join(path, dir, items[list.selected].name)) {
            char kind[APP_KIND_MAX];
            apps_kind(path, kind);
            if (always && apps_choose(kind, openers[id - WITH].name) < 0) dialog_message(&ui, "Not saved", strerror(errno));
            open_with(openers[id - WITH].name, path);
        }
    }
}

static void press_key(int key, int modifiers) {
    if (key == '\b') go_up();
    else if (key == KEY_LEFT && (modifiers & INPUT_ALT)) go_along(-1);
    else if (key == KEY_RIGHT && (modifiers & INPUT_ALT)) go_along(1);
    else if (key == KEY_UP && (modifiers & INPUT_ALT)) go_up();
    else if (key == '\n' && (modifiers & INPUT_ALT)) show_properties();
    else if (key == KEY_DELETE) remove_chosen(modifiers & INPUT_SHIFT);
    else if (key == CTRL('C') && (modifiers & INPUT_SHIFT)) copy_paths();
    else if (key == CTRL('C')) take(false);
    else if (key == CTRL('X')) take(true);
    else if (key == CTRL('V')) do_it(PASTE);
    else if (key == KEY_F2 || key == CTRL('R')) start_rename();
    else if (key == KEY_F5) refresh(NULL);
    else if (key == CTRL('N')) make_new(true);
    else if (key == CTRL('T')) new_tab(dir);
    else if (key == CTRL('W')) close_tab(now);
    else if (key == '\t' && (modifiers & INPUT_CTRL)) choose_tab((now + (modifiers & INPUT_SHIFT ? tab_count - 1 : 1)) % tab_count);
    else if (key == CTRL('F')) ui_focus(&ui, &search);
    else if (key == CTRL('L')) edit_address(true);
}

/* Look for what was typed; or with nothing there, show the folder again. */
static void find_typed(void) {
    list.top = 0;
    refresh(NULL);
}

/* ---- Dragging ---------------------------------------------------------------------------------- */

static void drag_out(void) {
    char label[80];
    int n;
    char **paths = chosen_paths(&n), *text = lines_of(paths);
    if (n == 1) snprintf(label, sizeof(label), "%.60s", strrchr(paths[0], '/') + 1);
    else snprintf(label, sizeof(label), "%d items", n);
    if (n > 0 && text) drag_start(ui.window, DRAG_FILES, text, strlen(text), label);
    free(text);
    free_paths(paths);
}

static void drop_in(const struct ui_action *a) {
    char to[PATH_MAX], *text = drag_take(ui.window, NULL);
    strcpy(to, dir);
    if (a->widget == &side && a->key < 0) to[0] = '\0';
    if (a->widget == &side && a->key >= 0) strcpy(to, places[a->key].path);
    if (a->widget == &list && a->key >= 0 && items[a->key].folder && !files_join(to, dir, items[a->key].name)) to[0] = '\0';
    if (text && to[0] && strcmp(to, trash_dir()) == 0) {    /* so that it can come back from there */
        int n, left;
        char **paths = paths_from(text, &n);
        bool *stayed = calloc((size_t)n + 1, sizeof(*stayed));
        if (stayed && !trash_put(paths, n, stayed, &left)) dialog_message(&ui, "Not deleted", "Not all of it could go to the trash.");
        free(stayed);
        free_paths(paths);
        refresh(NULL);
    } else if (text && to[0]) {
        transfer(text, to, !(a->modifiers & INPUT_CTRL));
    }
    free(text);
}

/* ---- The window ---------------------------------------------------------------------------------- */

/* The buttons of the bar, from the left; those that `show` does not name go away. */
static int place_button(struct ui_widget *w, int x, int width, bool show) {
    w->hidden = !show;
    if (!show) return x;
    ui_place(w, x, DO_Y, width, BUTTON_H);
    return x + width + 4;
}

static void place(void) {
    bool trash = strcmp(dir, trash_dir()) == 0, narrow = ui.width < 640;
    int right = ui.width - PAD, low = ui.height - LOW_H;
    side.hidden = beside_side.hidden = ui.width < 480;
    pane.hidden = !pane_on || ui.width < 720;
    search.hidden = narrow;
    int left = side.hidden ? PAD : SIDE_W + PAD, list_right = pane.hidden ? right : right - PANE_W;

    ui_place(&tab_strip, 0, 0, ui.width, TABS_H);
    ui_place(&back, PAD, GO_Y, 32, BUTTON_H);
    ui_place(&forward, PAD + 34, GO_Y, 32, BUTTON_H);
    ui_place(&up, PAD + 68, GO_Y, 32, BUTTON_H);
    ui_place(&again, PAD + 102, GO_Y, 32, BUTTON_H);
    int address = PAD + 140, end = narrow ? right : right - 218;
    ui_place(&where, address, GO_Y, end - address, BUTTON_H);
    ui_place(&crumbs, address, GO_Y, end - address, BUTTON_H);
    ui_place(&search, right - 210, GO_Y, 210, BUTTON_H);

    int x = place_button(&add, PAD, 82, !trash);
    x = place_button(&empty, x, 150, trash);
    x = place_button(&restore, x, 92, trash);
    struct ui_widget *const icons_of[] = { &b_cut, &b_copy, &b_paste, &b_rename, &b_trash };
    for (size_t i = 0; i < sizeof(icons_of) / sizeof(icons_of[0]); i++) x = place_button(icons_of[i], x, 34, !trash);
    x = place_button(&sort, x + 6, 84, ui.width >= 480);
    x = place_button(&view, x, 86, ui.width >= 480);
    place_button(&more, x, 34, true);
    place_button(&b_pane, right - 90, 90, ui.width >= 720);
    b_pane.value = pane_on;
    ui_place(&under_bar, 0, TOP_H - 3, ui.width, 1);

    bool rows = list.view == UI_VIEW_ROWS;
    int top = rows ? TOP_H + HEADS_H : TOP_H + 2;
    view.icon = rows ? "view-rows" : "view-grid";
    as_rows.value = rows;
    as_icons.value = !rows;
    heads.hidden = !rows;
    ui_place(&side, 4, TOP_H + 2, SIDE_W - 6, low - TOP_H - 4);
    ui_place(&beside_side, SIDE_W + 2, TOP_H - 2, 1, low - TOP_H + 2);
    ui_place(&heads, left, TOP_H, list_right - left, HEADS_H);
    ui_place(&list, left, top, list_right - left, low - top - 2);
    ui_place(&pane, list_right + 6, TOP_H + 4, PANE_W - 6, low - TOP_H - 10);
    ui_place(&over_status, 0, low, ui.width, 1);
    ui_place(&status, PAD + 6, low + 3, right - 90 - PAD, LOW_H - 5);
    ui_place(&as_rows, right - 60, low + 3, 28, LOW_H - 5);
    ui_place(&as_icons, right - 30, low + 3, 28, LOW_H - 5);

    columns = list.w >= 640 ? SORTS - 1 : list.w >= 330 ? 1 : 0;
    list.notes = columns ? notes : NULL;
    list.notes_w = columns * NOTE_W;
    for (int i = 0; i < count; i++) write_note(&items[i]);
    list.top = 0;
    if (list.selected >= 0 && marked() == 1) ui_choose(&list, list.selected);
    place_name_box();
    show_pane();
    ui_draw(&ui);
}

/* Another program may have changed what is in the folder. */
static void look_again(void) {
    if (access(dir, F_OK) < 0) go_near(dir);
    else if (files_look(dir) != seen) refresh(NULL);
    if (disks_changed()) {
        find_places();
        show_place();
        ui_draw(&ui);
    }
}

/* A click on one of the parts that bars.c draws. */
static void click_drawing(const struct ui_action *a) {
    if (a->widget == &tab_strip) {
        bool close;
        int i = tabs_at(a->x, &close);
        if (i == tab_count) new_tab(getenv("HOME") ? getenv("HOME") : "/");
        else if (i >= 0 && close) close_tab(i);
        else choose_tab(i);
    } else if (a->widget == &heads) {
        int by = heads_at(a->x);
        if (by >= 0) sort_by(by);
    } else if (a->widget == &crumbs) {
        char path[PATH_MAX];
        size_t n = crumbs_at(a->x);
        if (n == 0) {
            edit_address(true);
            return;
        }
        snprintf(path, sizeof(path), "%.*s", (int)n, dir);
        if (strcmp(path, dir) != 0) go_to(path, NULL);
    }
}

static void click_button(const struct ui_widget *w) {
    if (w == &back) go_along(-1);
    else if (w == &forward) go_along(1);
    else if (w == &up) go_up();
    else if (w == &again) refresh(NULL);
    else if (w == &b_cut) take(true);
    else if (w == &b_copy) take(false);
    else if (w == &b_paste) do_it(PASTE);
    else if (w == &b_rename) start_rename();
    else if (w == &b_trash) remove_chosen(false);
    else if (w == &restore) restore_chosen();
    else if (w == &empty) do_it(EMPTY_TRASH);
    else if (w == &b_pane) set_pane(!pane_on);
    else if (w == &as_rows) set_view(UI_VIEW_ROWS);
    else if (w == &as_icons) set_view(UI_VIEW_GRID);
}

int main(int argc, char **argv) {
    const char *home = getenv("HOME");
    char start[PATH_MAX];
    struct stat st;
    if (ui_open(&ui, "Files", 920, 560, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "filemanager: no desktop\n");
        return 1;
    }
    struct ui_widget *all[] = { &name_box, &list, &side, &tab_strip, &back, &forward, &up, &again, &crumbs, &where, &search, &add, &empty, &restore,
                                &b_cut, &b_copy, &b_paste, &b_rename, &b_trash, &sort, &view, &more, &b_pane, &heads, &pane, &status,
                                &as_rows, &as_icons, &under_bar, &beside_side, &over_status };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) ui_add(&ui, all[i]);
    list.draggable = list.bare = tab_strip.draggable = true;
    list.drops = side.drops = DRAG_FILES;
    where.hidden = true;
    pane.disabled = under_bar.disabled = beside_side.disabled = over_status.disabled = true;    /* only to look at */
    search.icon = "do-find";
    heads_show(&list, &order, &backwards, &columns);
    tab_count = 1;
    read_settings();
    snprintf(start, sizeof(start), "%s", argc > 1 ? argv[1] : home && access(home, R_OK) == 0 ? home : "/");
    place();
    char *name = NULL;
    if (stat(start, &st) == 0 && !S_ISDIR(st.st_mode) && (name = strrchr(start, '/')) != NULL) *name++ = '\0';
    go_to(name && start[0] == '\0' ? "/" : name || access(start, F_OK) == 0 ? start : "/", name);
    if (dir[0] == '\0') go_to("/", NULL);

    int64_t looked = now_ms(), typed = 0;       /* typed: when a search was, that still has to start; or 0 */
    int64_t clicked = 0;                        /* the same for a click on the chosen one's name, */
    bool may_rename = false;                    /* and its button is still down */
    while (!done) {
        struct ui_action a = ui_wait(&ui, clicked ? AGAIN_MS : typed ? TYPING_MS : LOOK_MS);
        if (renaming >= 0 && (a.kind == UI_CLOSED || (a.kind == UI_KEY && a.widget != &name_box) || a.kind == UI_DROPPED ||
                              ui.focus < 0 || ui.widgets[ui.focus] != &name_box)) {
            end_rename(a.kind != UI_DROPPED, false);        /* what is dropped is for an item by its number */
            if (a.widget == &list && a.id >= 0) a.id = list.selected;       /* it may be in another place now */
        }
        if (a.kind == UI_CLOSED) break;
        if (clicked && a.kind == UI_NOTHING && now_ms() - clicked >= AGAIN_MS - 20) {
            clicked = 0;
            start_rename();
        }
        if (a.kind != UI_NOTHING) {
            bool down = a.kind == UI_SELECTED && a.widget == &list && ui.held >= 0;
            clicked = a.kind == UI_SELECTED && a.widget == &list && ui.held < 0 && may_rename ? now_ms() : 0;
            may_rename = down && ui.may_choose && on_chosen_name();
        }
        if (a.kind == UI_ENTERED && a.widget == &name_box) end_rename(true, true);
        if (a.kind == UI_KEY && a.widget == &name_box && a.key == 27) end_rename(false, false);
        if (a.kind == UI_CHANGED && a.widget == &name_box) {
            place_name_box();
            ui_draw(&ui);
        }
        if (a.kind == UI_RESIZED) place();
        if (a.kind == UI_CLICKED && a.widget->kind == UI_DRAWING) click_drawing(&a);
        if (a.kind == UI_CLICKED && a.widget->kind == UI_BUTTON && !show_button_menu(a.widget)) click_button(a.widget);
        if (done) break;
        if (a.kind == UI_CLICKED && ui.open_menu < 0 && where.hidden && renaming < 0) ui_focus(&ui, &list);     /* the keys go on there */
        if (a.kind == UI_ENTERED && a.widget == &where) {
            char to[PATH_MAX];
            snprintf(to, sizeof(to), "%s", ui_text(&where));
            edit_address(false);
            go_to(to, NULL);
        }
        if (!where.hidden && (ui.focus < 0 || ui.widgets[ui.focus] != &where)) {      /* it lost the keys, */
            where.hidden = true;
            crumbs.hidden = false;
            ui_draw(&ui);
        }
        if (a.kind == UI_KEY && a.widget == &where && a.key == 27) edit_address(false);
        if (a.kind == UI_CHANGED && a.widget == &search) typed = now_ms();
        if (a.kind == UI_KEY && a.widget == &search && a.key == 27) {
            ui_text_set(&search, "");
            ui_focus(&ui, &list);
            typed = 1;
        }
        if (a.kind == UI_ENTERED && a.widget == &search) {
            ui_focus(&ui, &list);
            typed = 1;
        }
        if (typed && now_ms() - typed >= TYPING_MS) {
            typed = 0;
            find_typed();
        }
        if (a.kind == UI_SELECTED && a.widget == &list) chosen_changed();
        if ((a.kind == UI_SELECTED || a.kind == UI_OPENED) && a.widget == &side && a.id >= 0) go_to(places[a.id].path, NULL);
        if (a.kind == UI_OPENED && a.widget == &list) open_chosen();
        if (a.kind == UI_CONTEXT && a.widget == &side) show_place_menu(a.id);
        if (a.kind == UI_CONTEXT && a.widget == &list) {
            chosen_changed();
            show_menu(a.id);
        }
        if (a.kind == UI_MENU) do_it(a.id);
        if (a.kind == UI_PASTED) paste(a.id == 1);
        if (a.kind == UI_KEY && a.widget != &where && a.widget != &search && a.widget != &name_box) press_key(a.key, a.modifiers);
        if (a.kind == UI_DRAGGED && a.widget == &tab_strip) drag_tab(a.x);
        else if (a.kind == UI_DRAGGED) drag_out();
        if (a.kind == UI_DROPPED && a.id == DRAG_TAB) drop_tab(&a);
        else if (a.kind == UI_DROPPED) drop_in(&a);
        if (a.kind == UI_DRAG_ENDED) tab_drag_ended(a.key == 1, a.id != 0);
        while (waitpid(-1, NULL, WNOHANG) > 0) { }          /* what we started, and has ended */
        if (!done && now_ms() - looked >= LOOK_MS && ui.open_menu < 0 && ui.held < 0 && renaming < 0 && !tab_dragged) {
            look_again();
            looked = now_ms();
        }
    }
    ui_close(&ui);
    return 0;
}
