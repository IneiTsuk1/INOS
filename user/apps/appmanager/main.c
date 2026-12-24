/* Applications: what is installed and what the catalogue (/packages) has,
   what each may do, and installing and removing them. The work is done by
   /bin/app, so that both follow the same rules. */
#include "libc.h"
#include "apps.h"
#include "dialog.h"
#include "files.h"
#include "ui.h"

#define PAD     10
#define SIDE_W  150
#define INFO_H  176
#define LOW_H   46
#define LOOK_MS 2000
#define MOST    128

enum { INSTALLED, CATALOGUE };

/* What the list shows: an app, or a package and the app it would be. */
struct entry {
    char name[APP_NAME_MAX];                    /* the short name; "" for a package that is broken */
    char title[64], version[24], from[PATH_MAX];        /* from: the package; "" for an installed one */
    char text[900];                             /* as `app info` says it */
    bool own;
};

static struct ui ui;
static struct ui_widget side = UI_ICONS_INIT(UI_VIEW_SIDE), list = UI_ICONS_INIT(UI_VIEW_ROWS), info = UI_LABEL_INIT("");
static struct ui_widget start = UI_BUTTON_INIT("Open"), change = UI_BUTTON_INIT("Remove"), other = UI_BUTTON_INIT("Install a file...");
static const char *const places[] = { "Installed", "Catalogue" }, *const place_icons[] = { "place-computer", "place-downloads" };

static struct entry *entries;                   /* `count` of them */
static int count;
static struct app_info *installed;
static int installed_count;
static const char *names[MOST], *icons[MOST], *notes[MOST];
static char note_text[MOST][64];
static uint64_t seen;                           /* what the folders looked like */

static const struct app_info *installed_one(const char *name) {
    for (int i = 0; i < installed_count; i++) if (strcmp(installed[i].name, name) == 0) return &installed[i];
    return NULL;
}

static struct entry *chosen(void) {
    return list.selected >= 0 && list.selected < count ? &entries[list.selected] : NULL;
}

/* ---- What there is ------------------------------------------------------------------- */

/* What `app info` says of a package. Its first line is "Title 1.0 (id)". */
static void read_package(struct entry *e, const char *path) {
    const char *file = strrchr(path, '/') + 1;
    snprintf(e->from, sizeof(e->from), "%s", path);
    snprintf(e->title, sizeof(e->title), "%.60s", file);
    if (apps_ask("info", path, e->text, sizeof(e->text)) != 0) return;
    char line[160], *id, *version;
    snprintf(line, sizeof(line), "%.*s", (int)strcspn(e->text, "\n"), e->text);
    if ((id = strrchr(line, '(')) == NULL || id == line) return;
    id[-1] = '\0';
    if ((version = strrchr(line, ' ')) == NULL) return;
    *version++ = '\0';
    snprintf(e->title, sizeof(e->title), "%.60s", line);
    snprintf(e->version, sizeof(e->version), "%.20s", version);
    /* The catalogue's packages have the name of the app they hold. */
    size_t n = strlen(file) - strlen(APP_PACKAGE);
    if (n < sizeof(e->name)) snprintf(e->name, sizeof(e->name), "%.*s", (int)n, file);
}

static int by_title(const void *a, const void *b) {
    return strcasecmp(((const struct entry *)a)->title, ((const struct entry *)b)->title);
}

static struct entry *one_more(void) {
    struct entry *more = count < MOST ? realloc(entries, ((size_t)count + 1) * sizeof(*entries)) : NULL;
    if (more == NULL) return NULL;
    entries = more;
    memset(&entries[count], 0, sizeof(*entries));
    return &entries[count++];
}

static void read_catalogue(void) {
    char path[PATH_MAX];
    DIR *d = opendir(APPS_CATALOGUE);
    if (d == NULL) return;
    for (struct dirent *e; (e = readdir(d)) != NULL; ) {
        size_t n = strlen(e->d_name), end = strlen(APP_PACKAGE);
        if (n <= end || strcmp(e->d_name + n - end, APP_PACKAGE) != 0 || !files_join(path, APPS_CATALOGUE, e->d_name)) continue;
        struct entry *new = one_more();
        if (new) read_package(new, path);
    }
    closedir(d);
    if (count > 1) qsort(entries, (size_t)count, sizeof(*entries), by_title);
}

static void read_installed(void) {
    for (int i = 0; i < installed_count; i++) {
        struct entry *e = one_more();
        if (e == NULL) return;
        strcpy(e->name, installed[i].name);
        snprintf(e->title, sizeof(e->title), "%s", installed[i].title);
        snprintf(e->version, sizeof(e->version), "%s", installed[i].version);
        e->own = installed[i].own;
    }
}

/* May this user take it away? The parts of the system stay. */
static bool may_remove(const struct entry *e) {
    const struct app_info *app = installed_one(e->name);
    return app && (app->own || (geteuid() == 0 && strncmp(app->program, app->dir, strlen(app->dir)) == 0));
}

/* What the buttons say for the chosen one, and its text. */
static void show_chosen(void) {
    struct entry *e = chosen();
    const struct app_info *have = e ? installed_one(e->name) : NULL;
    if (e && e->text[0] == '\0') apps_ask("info", e->name, e->text, sizeof(e->text));
    info.label = e ? e->text : side.selected == CATALOGUE ? "Choose an app to see what it is, and what it may do." : "Choose an app.";
    start.disabled = have == NULL;
    if (side.selected == INSTALLED) {
        change.label = "Remove";
        change.disabled = e == NULL || !may_remove(e);
    } else {
        bool newer = have && e && strcmp(have->version, e->version) != 0;
        change.label = newer ? "Update" : "Install";
        change.disabled = e == NULL || e->name[0] == '\0' || (have && !newer);
    }
}

/* Read everything again; the same one stays chosen. */
static void refresh(void) {
    char was[APP_NAME_MAX] = "";
    if (chosen()) strcpy(was, chosen()->name);
    free(installed);
    installed = apps_installed(&installed_count);
    count = 0;
    if (side.selected == CATALOGUE) read_catalogue();
    else read_installed();
    int now = -1;
    for (int i = 0; i < count; i++) {
        const struct app_info *have = installed_one(entries[i].name);
        const char *what = side.selected == INSTALLED ? (entries[i].own ? "only yours" : "for everyone") : have ? "installed" : "";
        snprintf(note_text[i], sizeof(note_text[i]), "%s\t%s", entries[i].version, what);
        names[i] = entries[i].title;
        icons[i] = have ? entries[i].name : "file-app";
        notes[i] = note_text[i];
        if (was[0] && strcmp(was, entries[i].name) == 0) now = i;
    }
    ui_icons_set(&list, names, icons, notes, NULL, count);
    ui_choose(&list, now);
    show_chosen();
}

/* Changes when an app comes or goes. */
static uint64_t look(void) {
    char own[PATH_MAX];
    const char *home = getenv("HOME"), *const folders[] = { APPS_DIR, APPS_CATALOGUE, own };
    uint64_t sum = 0;
    struct stat st;
    if (home == NULL || !files_join(own, home, APPS_OWN_DIR)) own[0] = '\0';
    for (int i = 0; i < 3; i++) {
        int entries_there = 0;
        DIR *d = opendir(folders[i]);
        while (d && readdir(d)) entries_there++;
        if (d) closedir(d);
        if (stat(folders[i], &st) == 0) sum = sum * 1000003 + (uint64_t)st.st_mtime * 31 + (uint64_t)entries_there;
    }
    return sum;
}

/* ---- Doing something about it ------------------------------------------------------------- */

static void install_from(const char *package) {
    char text[1200], question[1400];
    if (apps_ask("info", package, text, sizeof(text)) != 0) {
        dialog_message(&ui, "Not a package", text);
        return;
    }
    snprintf(question, sizeof(question), "%s\nInstall it %s?", text, geteuid() == 0 ? "for everyone" : "for yourself");
    if (!dialog_confirm(&ui, "Install an app", question, "Install")) return;
    int result = apps_ask("install", package, text, sizeof(text));
    if (result != 0) dialog_message(&ui, "Not installed", text);
}

static void remove_chosen(void) {
    const struct entry *e = chosen();
    char text[600];
    if (e == NULL || !may_remove(e)) return;
    snprintf(text, sizeof(text), "Remove \"%s\"%s? Your files stay.", e->title, e->own ? "" : " for everyone");
    if (dialog_confirm(&ui, "Remove an app", text, "Remove") && apps_ask("remove", e->name, text, sizeof(text)) != 0) {
        dialog_message(&ui, "Not removed", text);
    }
}

static void start_chosen(void) {
    const struct entry *e = chosen();
    if (e == NULL || installed_one(e->name) == NULL) return;
    pid_t pid = fork();
    if (pid == 0) {
        execv("/bin/app", (char *[]){ "app", "run", (char *)e->name, NULL });
        _exit(127);
    }
    if (pid < 0) dialog_message(&ui, "Not started", strerror(errno));
}

static void install_file(void) {
    char path[PATH_MAX];
    const char *home = getenv("HOME");
    snprintf(path, sizeof(path), "%s/Downloads", home ? home : "");
    if (access(path, R_OK) < 0) snprintf(path, sizeof(path), "%s", home ? home : "/");
    if (dialog_open_file(&ui, "Install an app", path)) install_from(path);
}

static void dropped(void) {
    char *files = drag_take(ui.window, NULL);
    if (files) files[strcspn(files, "\n")] = '\0';
    if (files && files[0]) install_from(files);
    free(files);
}

/* ---- The window --------------------------------------------------------------------------------- */

static void place(void) {
    int left = SIDE_W + PAD, wide = ui.width - left - PAD, low = ui.height - LOW_H;
    ui_place(&side, 4, PAD, SIDE_W, ui.height - 2 * PAD);
    ui_place(&list, left, PAD, wide, low - INFO_H - 2 * PAD);
    ui_place(&info, left + 6, low - INFO_H, wide - 12, INFO_H);
    ui_place(&other, left, low + 8, 124, 28);
    ui_place(&start, ui.width - PAD - 174, low + 8, 84, 28);
    ui_place(&change, ui.width - PAD - 84, low + 8, 84, 28);
}

static void show_again(void) {
    refresh();
    ui_draw(&ui);
    seen = look();
}

int main(void) {
    if (ui_open(&ui, "Applications", 680, 500, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "appmanager: no desktop\n");
        return 1;
    }
    struct ui_widget *all[] = { &list, &side, &info, &other, &start, &change };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) ui_add(&ui, all[i]);
    ui_icons_set(&side, places, place_icons, NULL, NULL, 2);
    ui_choose(&side, INSTALLED);
    list.drops = DRAG_FILES;
    place();
    show_again();
    for (;;) {
        struct ui_action a = ui_wait(&ui, LOOK_MS);
        bool again = false;
        if (a.kind == UI_CLOSED) break;
        if (a.kind == UI_RESIZED) {
            place();
            ui_draw(&ui);
        }
        if (a.kind == UI_SELECTED && a.widget == &side) {
            list.selected = -1;
            again = true;
        }
        if (a.kind == UI_SELECTED && a.widget == &list) {
            show_chosen();
            ui_draw(&ui);
        }
        if (a.kind == UI_OPENED && a.widget == &list) start_chosen();
        if (a.kind == UI_CLICKED && a.widget == &start) start_chosen();
        if (a.kind == UI_CLICKED && a.widget == &change) {
            if (side.selected == INSTALLED) remove_chosen();
            else if (chosen()) install_from(chosen()->from);
            again = true;
        }
        if (a.kind == UI_CLICKED && a.widget == &other) {
            install_file();
            again = true;
        }
        if (a.kind == UI_DROPPED) {
            dropped();
            again = true;
        }
        if (a.kind == UI_KEY && a.key == KEY_DELETE && side.selected == INSTALLED) {
            remove_chosen();
            again = true;
        }
        while (waitpid(-1, NULL, WNOHANG) > 0) { }      /* apps we started, that have ended */
        if (again || (a.kind == UI_NOTHING && look() != seen)) show_again();
    }
    ui_close(&ui);
    return 0;
}
