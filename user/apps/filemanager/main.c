/* Files, the file manager: a place at the left, what is in it at the right.
   A double click or Enter opens; the right button has a menu; files can be
   dragged into folders, to the places at the left, and to and from other
   windows (with Ctrl they are copied, not moved).

   `app run filemanager [FOLDER | FILE]`: with a file, it is chosen in its folder */
#include "filemanager.h"
#include "icon.h"

#define SIDE_W    158
#define TOP_H     48                    /* the buttons, and where we are */
#define LOW_H     26                    /* the line at the bottom */
#define PAD       10
#define MOST      5000                  /* items shown of a folder */
#define HISTORY   40
#define PLACES    32
#define LOOK_MS   2000                  /* how often to see if something changed */
#define CTRL(c)   ((c) & 0x1F)

enum { OPEN = 1, CUT, COPY, PASTE, RENAME, TRASH, DELETE, PROPERTIES, NEW_FOLDER, NEW_FILE, SELECT_ALL, HIDDEN,
       BY_NAME, BY_DATE, BY_SIZE, TERMINAL, RESTORE, EMPTY_TRASH, OPEN_WITH, ALWAYS_WITH, NEW_WINDOW, WITH = 100 };

struct item {
    char *name;
    const char *icon;
    char note[48];
    bool folder;
    uint64_t size, changed;
};

static struct ui ui;
static struct ui_widget back = UI_ICON_BUTTON_INIT("back", "Back"), forward = UI_ICON_BUTTON_INIT("forward", "Forward");
static struct ui_widget up = UI_ICON_BUTTON_INIT("up", "Up"), add = UI_ICON_BUTTON_INIT("new-folder", "New folder");
static struct ui_widget view = UI_ICON_BUTTON_INIT("view-rows", "List or icons");
static struct ui_widget where = UI_TEXTBOX_INIT, side = UI_ICONS_INIT(UI_VIEW_SIDE);
static struct ui_widget list = UI_ICONS_INIT(UI_VIEW_GRID), status = UI_LABEL_INIT("");

static char dir[PATH_MAX];              /* the folder that shows, from the root */
static struct item *items;
static const char **names, **icons, **notes;    /* the same, as the toolkit wants it */
static bool *marks;
static int count, room;
static bool hidden_too, cut_more;
static int order = BY_NAME;
static uint32_t seen;                   /* what was in the folder, in one number */
static char said[200];

static char trail[HISTORY][PATH_MAX];   /* where we were, and with Back, where we were then */
static int trail_at, trail_end;

static struct place { char label[32], path[128]; const char *icon; } places[PLACES];
static const char *place_names[PLACES], *place_icons[PLACES];
static int place_count;

/* What Ctrl+X took, as it went to the clipboard. If just that comes back, it
   is moved. */
static char *cut;

/* ---- What is in a folder -------------------------------------------------------------- */

static int compare(const void *a, const void *b) {
    const struct item *x = a, *y = b;
    if (x->folder != y->folder) return x->folder ? -1 : 1;
    if (order == BY_DATE && x->changed != y->changed) return x->changed > y->changed ? -1 : 1;
    if (order == BY_SIZE && x->size != y->size) return x->size > y->size ? -1 : 1;
    int by_name = strcasecmp(x->name, y->name);
    return by_name ? by_name : strcmp(x->name, y->name);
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

static void add_item(const char *name) {
    char path[PATH_MAX], when[24] = "", size[24] = "";
    struct stat st;
    struct tm t;
    if (!files_join(path, dir, name) || (stat(path, &st) < 0 && lstat(path, &st) < 0)) return;
    if (count == room && !more_room()) return;
    struct item *it = &items[count];
    *it = (struct item){ .name = strdup(name), .icon = icon_for_file(name, &st), .folder = S_ISDIR(st.st_mode),
                         .size = (uint64_t)st.st_size, .changed = (uint64_t)st.st_mtime };
    if (it->name == NULL) return;
    time_t changed = (time_t)st.st_mtime;
    if (changed && localtime_r(&changed, &t)) strftime(when, sizeof(when), "%d %b %Y", &t);
    if (!it->folder) size_text(size, sizeof(size), it->size);
    snprintf(it->note, sizeof(it->note), "%s%s%s", when, when[0] && size[0] ? "   " : "", size);
    count++;
}

static int marked(void) {
    int n = 0;
    for (int i = 0; i < count; i++) n += marks[i];
    return n;
}

static void say(void) {
    char size[24];
    uint64_t bytes = 0;
    int n = marked();
    for (int i = 0; i < count; i++) if (marks[i] && !items[i].folder) bytes += items[i].size;
    size_text(size, sizeof(size), bytes);
    if (n == 1) {
        for (int i = 0; i < count; i++) if (marks[i]) snprintf(said, sizeof(said), "%.100s   %s", items[i].name, items[i].note);
    } else if (n > 1) {
        snprintf(said, sizeof(said), "%d of %d chosen, %s", n, count, size);
    } else {
        snprintf(said, sizeof(said), "%d item%s%s", count, count == 1 ? "" : "s", cut_more ? ". There are more, which do not show" : "");
    }
    status.label = said;
}

/* Read the folder again. What was chosen stays chosen, by name; `choose` is
   chosen instead if it is not NULL. */
static void read_folder(const char *choose) {
    int was = count, top = list.top;
    char **chosen = calloc((size_t)was + 1, sizeof(*chosen));
    for (int i = 0, n = 0; i < was; i++) {
        if (chosen && marks[i]) chosen[n++] = items[i].name;
        else free(items[i].name);
    }
    count = 0;
    cut_more = false;
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d)) != NULL; ) {
        if (!shows(e->d_name)) continue;
        if (count == MOST) {
            cut_more = true;
            break;
        }
        add_item(e->d_name);
    }
    if (d) closedir(d);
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
    ui_icons_set(&list, names, icons, notes, marks, count);
    list.top = top;
    if (choose && first >= 0) ui_choose(&list, first);
    else if (list.top >= count) list.top = 0;
    list.selected = list.anchor = first;
    seen = files_look(dir);
    say();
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

static void show_dir(const char *choose) {
    const char *name = strcmp(dir, "/") == 0 ? "Computer" : strcmp(dir, trash_dir()) == 0 ? "Trash" : strrchr(dir, '/') + 1;
    char title[64];
    for (int i = 0; i < count; i++) marks[i] = false;       /* of the folder before */
    list.top = 0;
    read_folder(choose);
    find_places();
    show_place();
    ui_text_set(&where, dir);
    back.disabled = trail_at == 0;
    forward.disabled = trail_at == trail_end;
    up.disabled = strcmp(dir, "/") == 0;
    snprintf(title, sizeof(title), "%s", name);
    window_title(ui.window, title);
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
    char real[PATH_MAX];
    if (!can_go(path, real)) return;
    if (strcmp(real, dir) != 0 && dir[0]) {
        if (trail_at == HISTORY - 1) {          /* the oldest is forgotten */
            memmove(trail[0], trail[1], sizeof(trail) - sizeof(trail[0]));
            trail_at--;
        }
        strcpy(trail[trail_at], dir);
        trail_end = ++trail_at;
    }
    strcpy(dir, real);
    strcpy(trail[trail_at], dir);
    show_dir(choose);
}

static void go_along(int by) {
    char real[PATH_MAX];
    int to = trail_at + by;
    if (to < 0 || to > trail_end || !can_go(trail[to], real)) return;
    trail_at = to;
    strcpy(dir, real);
    show_dir(NULL);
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

/* The chosen ones' paths: `*n` of them. free_paths them. */
static char **chosen_paths(int *n) {
    char path[PATH_MAX], **paths = calloc((size_t)count + 1, sizeof(*paths));
    *n = 0;
    for (int i = 0; paths && i < count; i++) {
        if (!marks[i] || !files_join(path, dir, items[i].name) || (paths[*n] = strdup(path)) == NULL) continue;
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

static void take(bool moving) {
    int n;
    char **paths = chosen_paths(&n), *text = lines_of(paths);
    free(cut);
    cut = NULL;
    if (n > 0 && text && clipboard_copy(ui.window, text, strlen(text)) == 0) {
        snprintf(said, sizeof(said), "%d item%s %s", n, n == 1 ? "" : "s", moving ? "to move: paste them somewhere" : "copied");
        ui_redraw(&ui, &status);
        if (moving) cut = strdup(text);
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

static void paste(void) {
    char *text = clipboard_take(ui.window, NULL);
    if (text == NULL) return;
    bool move = cut && strcmp(cut, text) == 0;
    if (move) {                                 /* it can be moved only once */
        free(cut);
        cut = NULL;
    }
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
    say();
    ui_draw(&ui);
}

static bool good_name(const char *name) {
    if (name[0] && !strchr(name, '/') && strcmp(name, ".") != 0 && strcmp(name, "..") != 0) return true;
    dialog_message(&ui, "Not a name", "A name has at least one character, and no '/'.");
    return false;
}

static void make_new(bool folder) {
    char name[UI_TEXT_MAX], path[PATH_MAX];
    if (!files_free_name(path, dir, folder ? "New folder" : "New file.txt")) return;
    snprintf(name, sizeof(name), "%s", strrchr(path, '/') + 1);
    if (!dialog_input(&ui, folder ? "New folder" : "New text file", "Its name:", name, sizeof(name)) || !good_name(name)) return;
    int fd = -1;
    bool ok = files_join(path, dir, name) &&
              (folder ? mkdir(path, 0777) : (fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666))) >= 0;
    if (!ok) dialog_message(&ui, folder ? "New folder" : "New text file", strerror(errno));
    if (fd >= 0) close(fd);
    refresh(ok ? name : NULL);
}

static void rename_chosen(void) {
    char name[UI_TEXT_MAX], from[PATH_MAX], to[PATH_MAX];
    struct stat st;
    int i = list.selected;
    if (i < 0 || marked() != 1 || strlen(items[i].name) >= sizeof(name) || !files_join(from, dir, items[i].name)) return;
    strcpy(name, items[i].name);
    if (!dialog_input(&ui, "Rename", "A new name:", name, sizeof(name)) || strcmp(name, items[i].name) == 0 || !good_name(name)) return;
    if (!files_join(to, dir, name)) errno = ENAMETOOLONG;
    else if (lstat(to, &st) == 0) errno = EEXIST;
    else if (rename(from, to) == 0) {
        refresh(name);
        return;
    }
    dialog_message(&ui, "Not renamed", strerror(errno));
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

static struct ui_menu menu;
static struct app_info openers[UI_MENU_ITEMS];

static void menu_add(const char *text, int id) {
    if (menu.count == UI_MENU_ITEMS) return;
    menu.items[menu.count] = text;
    menu.ids[menu.count++] = id;
}

static bool always;                     /* the app that is picked opens every file of this kind */

/* The apps that open what is chosen. The last line shows them again, to pick one for
   every such file from now on. */
static void menu_open_with(bool for_always) {
    static char line[80];           /* the menu keeps no copy */
    char path[PATH_MAX], kind[APP_KIND_MAX];
    struct app_info chosen;
    int installed, i = list.selected;
    if (i < 0 || !files_join(path, dir, items[i].name)) return;
    struct app_info *all = apps_installed(&installed);
    menu.count = 0;
    always = for_always;
    for (int a = 0; a < installed && menu.count < UI_MENU_ITEMS - 1; a++) {
        if (apps_opens(&all[a], path) == 0) continue;
        openers[menu.count] = all[a];
        menu_add(openers[menu.count].title, WITH + menu.count);
    }
    free(all);
    apps_kind(path, kind);
    if (menu.count > 0 && kind[0] && !always) {
        bool text = strcmp(kind, "text") == 0, have = apps_chosen(kind, &chosen);
        const char *what = text ? "other text" : kind;
        if (have) snprintf(line, sizeof(line), "%s: always %s. Change...", what, chosen.title);
        else snprintf(line, sizeof(line), "%s: always with...", what);
        menu_add(line, ALWAYS_WITH);
    }
    if (menu.count == 0) dialog_message(&ui, "Open with", "No app opens this.");
    else ui_popup(&ui, &menu);
}

static void show_menu(int item) {
    bool trash = strcmp(dir, trash_dir()) == 0;
    int n = marked();
    menu.count = 0;
    if (item >= 0 && trash) {
        menu_add("Put back", RESTORE);
        menu_add("Delete for ever...", DELETE);
        menu_add("Properties", PROPERTIES);
    } else if (item >= 0) {
        if (n == 1) menu_add("Open", OPEN);
        if (n == 1 && items[item].folder) menu_add("Open in a new window", NEW_WINDOW);
        if (n == 1 && !items[item].folder) menu_add("Open with...", OPEN_WITH);
        menu_add("Cut", CUT);
        menu_add("Copy", COPY);
        if (n == 1) menu_add("Rename...", RENAME);
        menu_add("Move to the trash", TRASH);
        menu_add("Delete for ever...", DELETE);
        menu_add("Properties", PROPERTIES);
    } else {
        if (trash) menu_add("Empty the trash...", EMPTY_TRASH);
        if (!trash) menu_add("New folder...", NEW_FOLDER);
        if (!trash) menu_add("New text file...", NEW_FILE);
        if (!trash) menu_add("Paste", PASTE);
        menu_add("Select all", SELECT_ALL);
        menu_add(hidden_too ? "Hide hidden files" : "Show hidden files", HIDDEN);
        menu_add("Sort by name", BY_NAME);
        menu_add("Sort by date", BY_DATE);
        menu_add("Sort by size", BY_SIZE);
        if (!trash) menu_add("Open a terminal here", TERMINAL);
        menu_add("Properties", PROPERTIES);
    }
    ui_popup(&ui, &menu);
}

static void do_it(int id) {
    char path[PATH_MAX];
    switch (id) {
    case OPEN:        open_chosen(); break;
    case OPEN_WITH:   menu_open_with(false); break;
    case ALWAYS_WITH: menu_open_with(true); break;
    case NEW_WINDOW:  if (files_join(path, dir, items[list.selected].name)) open_window(path); break;
    case CUT:         take(true); break;
    case COPY:        take(false); break;
    case PASTE:       clipboard_ask(ui.window); break;      /* UI_PASTED comes */
    case RENAME:      rename_chosen(); break;
    case TRASH:       remove_chosen(false); break;
    case DELETE:      remove_chosen(true); break;
    case PROPERTIES:  show_properties(); break;
    case NEW_FOLDER:  make_new(true); break;
    case NEW_FILE:    make_new(false); break;
    case SELECT_ALL:  select_all(); break;
    case TERMINAL:    open_terminal(dir); break;
    case RESTORE:     restore_chosen(); break;
    case EMPTY_TRASH: select_all(); remove_chosen(true); break;
    case HIDDEN:      hidden_too = !hidden_too; refresh(NULL); break;
    case BY_NAME: case BY_DATE: case BY_SIZE:
        order = id;
        refresh(NULL);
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
    else if (key == KEY_DELETE) remove_chosen(modifiers & INPUT_SHIFT);
    else if (key == CTRL('C')) take(false);
    else if (key == CTRL('X')) take(true);
    else if (key == CTRL('V')) do_it(PASTE);
    else if (key == CTRL('R')) rename_chosen();
    else if (key == CTRL('N')) make_new(true);
    else if (key == CTRL('L')) {
        where.anchor = 0;
        where.cursor = (int)strlen(where.text);
        ui_focus(&ui, &where);
        ui_redraw(&ui, &where);
    }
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

static void place(void) {
    int left = SIDE_W + PAD, right = ui.width - PAD;
    ui_place(&back, PAD, PAD, 32, 28);
    ui_place(&forward, PAD + 34, PAD, 32, 28);
    ui_place(&up, PAD + 68, PAD, 32, 28);
    ui_place(&view, right - 32, PAD, 32, 28);
    ui_place(&add, right - 66, PAD, 32, 28);
    ui_place(&where, left, PAD, right - 74 - left, 28);
    ui_place(&side, 4, TOP_H, SIDE_W, ui.height - TOP_H - PAD);
    ui_place(&list, left, TOP_H, right - left, ui.height - TOP_H - LOW_H);
    ui_place(&status, left + 4, ui.height - LOW_H + 2, right - left - 8, LOW_H - 4);
    list.top = 0;
    if (list.selected >= 0 && marked() == 1) ui_choose(&list, list.selected);
    ui_draw(&ui);
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Another program may have changed what is in the folder. */
static void look_again(void) {
    char above[PATH_MAX];
    if (access(dir, F_OK) < 0) {                /* the folder has gone: the nearest one above */
        strcpy(above, dir);
        while (access(above, F_OK) < 0) {
            char *slash = strrchr(above, '/');
            slash[slash == above] = '\0';
        }
        go_to(above, NULL);
    } else if (files_look(dir) != seen) {
        refresh(NULL);
    }
    if (disks_changed()) {
        find_places();
        show_place();
        ui_draw(&ui);
    }
}

int main(int argc, char **argv) {
    const char *home = getenv("HOME");
    char start[PATH_MAX];
    struct stat st;
    if (ui_open(&ui, "Files", 760, 480, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "filemanager: no desktop\n");
        return 1;
    }
    struct ui_widget *all[] = { &list, &side, &back, &forward, &up, &where, &add, &view, &status };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) ui_add(&ui, all[i]);
    list.draggable = true;
    list.drops = side.drops = DRAG_FILES;
    snprintf(start, sizeof(start), "%s", argc > 1 ? argv[1] : home && access(home, R_OK) == 0 ? home : "/");
    place();
    char *name = NULL;
    if (stat(start, &st) == 0 && !S_ISDIR(st.st_mode) && (name = strrchr(start, '/')) != NULL) *name++ = '\0';
    go_to(name && start[0] == '\0' ? "/" : name || access(start, F_OK) == 0 ? start : "/", name);
    if (dir[0] == '\0') go_to("/", NULL);

    int64_t looked = now_ms();
    for (;;) {
        struct ui_action a = ui_wait(&ui, LOOK_MS);
        if (a.kind == UI_CLOSED) break;
        if (a.kind == UI_RESIZED) place();
        if (a.kind == UI_CLICKED && a.widget == &back) go_along(-1);
        if (a.kind == UI_CLICKED && a.widget == &forward) go_along(1);
        if (a.kind == UI_CLICKED && a.widget == &up) go_up();
        if (a.kind == UI_CLICKED && a.widget == &add) make_new(true);
        if (a.kind == UI_CLICKED && a.widget == &view) {
            list.view = list.view == UI_VIEW_GRID ? UI_VIEW_ROWS : UI_VIEW_GRID;
            view.icon = list.view == UI_VIEW_GRID ? "view-rows" : "view-grid";
            place();
        }
        if (a.kind == UI_ENTERED && a.widget == &where) {
            go_to(ui_text(&where), NULL);
            ui_focus(&ui, &list);
        }
        if (a.kind == UI_SELECTED && a.widget == &list) {
            say();
            ui_redraw(&ui, &status);
        }
        if ((a.kind == UI_SELECTED || a.kind == UI_OPENED) && a.widget == &side && a.id >= 0) go_to(places[a.id].path, NULL);
        if (a.kind == UI_OPENED && a.widget == &list) open_chosen();
        if (a.kind == UI_CONTEXT && a.widget == &list) {
            say();
            show_menu(a.id);
        }
        if (a.kind == UI_MENU) do_it(a.id);
        if (a.kind == UI_PASTED) paste();
        if (a.kind == UI_KEY && a.widget != &where) press_key(a.key, a.modifiers);
        if (a.kind == UI_DRAGGED) drag_out();
        if (a.kind == UI_DROPPED) drop_in(&a);
        while (waitpid(-1, NULL, WNOHANG) > 0) { }          /* what we started, and has ended */
        if (now_ms() - looked >= LOOK_MS && ui.open_menu < 0 && ui.held < 0) {
            look_again();
            looked = now_ms();
        }
    }
    ui_close(&ui);
    return 0;
}
