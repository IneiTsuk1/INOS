/* Applications: what is installed, what the catalogues have (docs/packages.md),
   what is newer there, what each may do, and installing, updating and
   removing them. The work is done by /bin/app, so that both follow the same rules. */
#include "libc.h"
#include "admin.h"
#include "apps.h"
#include "catalogue.h"
#include "dialog.h"
#include "files.h"
#include "install.h"
#include "ui.h"

#define PAD     10
#define SIDE_W  150
#define INFO_H  176
#define LOW_H   46
#define LOOK_MS 2000
#define REFRESH_MS 100              /* the same, while the catalogues are being fetched */
#define MOST    128

enum { INSTALLED, CATALOGUE, UPDATES };

/* What the list shows: an app that is installed, or one that can be. */
struct entry {
    char name[APP_NAME_MAX];                    /* the short name */
    char title[24], version[16];
    char text[900];                             /* what it is and may do */
    bool own;                                   /* it is, or would be, only this user's */
};

static struct ui ui;
static struct ui_widget side = UI_ICONS_INIT(UI_VIEW_SIDE), list = UI_ICONS_INIT(UI_VIEW_ROWS), info = UI_LABEL_INIT("");
static struct ui_widget start = UI_BUTTON_INIT("Open"), change = UI_BUTTON_INIT("Remove"), other = UI_BUTTON_INIT("Install a file...");
static const char *const places[] = { "Installed", "Catalogue", "Updates" };
static const char *const place_icons[] = { "place-computer", "place-downloads", "place-updates" };

static struct entry *entries;                   /* `count` of them */
static int count;
static struct app_info *installed;
static int installed_count;
static const char *names[MOST], *icons[MOST], *notes[MOST];
static char note_text[MOST][64];
static uint64_t seen;                           /* what the folders looked like */
static pid_t refreshing;                        /* `app refresh`, which may have to wait for a server */

static const struct app_info *installed_one(const char *name) {
    for (int i = 0; i < installed_count; i++) if (strcmp(installed[i].name, name) == 0) return &installed[i];
    return NULL;
}

static struct entry *chosen(void) {
    return list.selected >= 0 && list.selected < count ? &entries[list.selected] : NULL;
}

/* ---- What there is ------------------------------------------------------------------- */

static struct entry *one_more(void) {
    struct entry *more = count < MOST ? realloc(entries, ((size_t)count + 1) * sizeof(*entries)) : NULL;
    if (more == NULL) return NULL;
    entries = more;
    memset(&entries[count], 0, sizeof(*entries));
    return &entries[count++];
}

/* What the catalogues have: all of it, or only what is newer than here. */
static void read_offers(bool updates) {
    int offered;
    struct catalogue_app *all = catalogue_all(&offered);
    for (int i = 0; i < offered; i++) {
        const struct app_info *have = installed_one(all[i].app.name);
        if (updates && (have == NULL || catalogue_update(have, all, offered) != &all[i])) continue;
        struct entry *e = one_more();
        if (e == NULL) break;
        strcpy(e->name, all[i].app.name);
        strcpy(e->title, all[i].app.title);
        strcpy(e->version, all[i].app.version);
        e->own = have ? have->own : geteuid() != 0;
        apps_describe(&all[i].app, e->text, sizeof(e->text));
        size_t used = strlen(e->text);
        snprintf(e->text + used, sizeof(e->text) - used, "Signed by %s\n", all[i].source.name);
    }
    free(all);
}

/* Ask the sources again, without waiting for them. */
static void begin_refresh(void) {
    if (refreshing > 0) return;
    refreshing = fork();
    if (refreshing != 0) return;
    int null = open("/dev/null", O_WRONLY);
    if (null >= 0) dup2(null, STDERR_FILENO);       /* what a source has, is what it had the last time */
    execv("/bin/app", (char *[]){ "app", "refresh", NULL });
    _exit(127);
}

static void read_installed(void) {
    for (int i = 0; i < installed_count; i++) {
        struct entry *e = one_more();
        if (e == NULL) return;
        strcpy(e->name, installed[i].name);
        strcpy(e->title, installed[i].title);
        strcpy(e->version, installed[i].version);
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
    static const char *const hints[] = {
        "Choose an app.", "Choose an app to see what it is, and what it may do.", "Choose an app to see what is newer.",
    };
    struct entry *e = chosen();
    const struct app_info *have = e ? installed_one(e->name) : NULL;
    if (e && e->text[0] == '\0') apps_ask((const char *const[]){ "info", e->name, NULL }, e->text, sizeof(e->text));
    info.label = e ? e->text : side.selected == UPDATES && count == 0 ? "Everything is up to date." : hints[side.selected];
    start.disabled = have == NULL;
    other.label = side.selected == UPDATES ? "Update all" : "Install a file...";
    other.disabled = side.selected == UPDATES && count == 0;
    if (side.selected == INSTALLED) {
        change.label = "Remove";
        change.disabled = e == NULL || !may_remove(e);
    } else {
        bool newer = have && apps_compare_versions(e->version, have->version) > 0;
        change.label = newer || side.selected == UPDATES ? "Update" : "Install";
        change.disabled = e == NULL || (have && !newer);
    }
}

/* Read everything again; the same one stays chosen. */
static void refresh(void) {
    char was[APP_NAME_MAX] = "";
    if (chosen()) strcpy(was, chosen()->name);
    free(installed);
    installed = apps_installed(&installed_count);
    count = 0;
    if (side.selected == INSTALLED) read_installed();
    else read_offers(side.selected == UPDATES);
    int now = -1;
    for (int i = 0; i < count; i++) {
        const struct app_info *have = installed_one(entries[i].name);
        const char *what = side.selected == INSTALLED ? (entries[i].own ? "only yours" : "for everyone") : have == NULL ? "" :
                           apps_compare_versions(entries[i].version, have->version) > 0 ? "newer" : "installed";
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
    const char *home = getenv("HOME"), *const folders[] = { APPS_DIR, own };
    uint64_t sum = 0;
    struct stat st;
    if (home == NULL || !files_join(own, home, APPS_OWN_DIR)) own[0] = '\0';
    for (int i = 0; i < 2; i++) {
        int entries_there = 0;
        DIR *d = opendir(folders[i]);
        while (d && readdir(d)) entries_there++;
        if (d) closedir(d);
        if (stat(folders[i], &st) == 0) sum = sum * 1000003 + (uint64_t)st.st_mtime * 31 + (uint64_t)entries_there;
    }
    return sum;
}

/* ---- Doing something about it ------------------------------------------------------------- */

static void install_file_from(const char *package) {
    char text[1200];
    if (install_package(&ui, package, text, sizeof(text)) == INSTALL_FAILED) dialog_message(&ui, "Not installed", text);
}

/* `app install NAME`, or `app upgrade NAME` (NULL: all). For everyone's apps
   it takes root's password. The names are short names: letters, digits, '-' and '_'. */
static void change_apps(const char *what, const char *name, bool own) {
    char text[1200], command[80];
    bool failed;
    if (own) {
        failed = apps_ask((const char *const[]){ what, name, NULL }, text, sizeof(text)) != 0;
    } else {
        snprintf(command, sizeof(command), "/bin/app %s %s", what, name ? name : "");
        failed = admin_run(&ui, "This changes the apps for everyone.", command, text, sizeof(text)) == ADMIN_FAILED;
    }
    if (failed) dialog_message(&ui, strcmp(what, "install") == 0 ? "Not installed" : "Not updated", text);
}

static void install_chosen(void) {
    const struct entry *e = chosen();
    char question[1100];
    if (e == NULL) return;
    if (installed_one(e->name)) {
        change_apps("upgrade", e->name, e->own);
        return;
    }
    snprintf(question, sizeof(question), "%s\nInstall it %s?", e->text, e->own ? "for yourself" : "for everyone");
    if (dialog_confirm(&ui, "Install an app", question, "Install")) change_apps("install", e->name, true);
}

/* This user's own, and everyone's. */
static void update_all(void) {
    bool own = false, everyones = false;
    for (int i = 0; i < count; i++) {
        own |= entries[i].own;
        everyones |= !entries[i].own;
    }
    if (own) change_apps("upgrade", NULL, true);
    if (everyones) change_apps("upgrade", NULL, false);
}

static void remove_chosen(void) {
    const struct entry *e = chosen();
    char text[600];
    if (e == NULL || !may_remove(e)) return;
    snprintf(text, sizeof(text), "Remove \"%s\"%s? Your files stay.", e->title, e->own ? "" : " for everyone");
    if (dialog_confirm(&ui, "Remove an app", text, "Remove") && apps_ask((const char *const[]){ "remove", e->name, NULL }, text, sizeof(text)) != 0) {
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
    if (dialog_open_file(&ui, "Install an app", path)) install_file_from(path);
}

static void dropped(void) {
    char *files = drag_take(ui.window, NULL);
    if (files) files[strcspn(files, "\n")] = '\0';
    if (files && files[0]) install_file_from(files);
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
    ui_icons_set(&side, places, place_icons, NULL, NULL, 3);
    ui_choose(&side, INSTALLED);
    list.drops = DRAG_FILES;
    place();
    show_again();
    begin_refresh();
    for (;;) {
        struct ui_action a = ui_wait(&ui, refreshing > 0 ? REFRESH_MS : LOOK_MS);
        bool again = false;
        if (a.kind == UI_CLOSED) break;
        if (a.kind == UI_RESIZED) {
            place();
            ui_draw(&ui);
        }
        if (a.kind == UI_SELECTED && a.widget == &side) {
            list.selected = -1;
            if (side.selected != INSTALLED) begin_refresh();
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
            else install_chosen();
            again = true;
        }
        if (a.kind == UI_CLICKED && a.widget == &other) {
            if (side.selected == UPDATES) update_all();
            else install_file();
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
        for (pid_t ended; (ended = waitpid(-1, NULL, WNOHANG)) > 0; ) {     /* apps we started, or the refresh */
            if (ended != refreshing) continue;
            refreshing = 0;
            again |= side.selected != INSTALLED;
        }
        if (again || (a.kind == UI_NOTHING && look() != seen)) show_again();
    }
    ui_close(&ui);
    return 0;
}
