#include "dialog.h"
#include "ui_internal.h"
#include "dirent.h"

#define MARGIN   16
#define GAP      8
#define BUTTON_H 28
#define LEAST_BUTTON 76
#define MOST_BUTTONS 4
#define ESCAPE   27

static bool open_dialog(struct ui *ui, struct ui *owner, const char *title, int w, int h) {
    return (owner ? ui_open_dialog(ui, owner, title, w, h, 0) : ui_open(ui, title, w, h, 0)) == 0;
}

static bool cancelled(const struct ui_action *a) {
    return a->kind == UI_CLOSED || (a->kind == UI_KEY && a->key == ESCAPE);
}

/* ---- Questions ---------------------------------------------------------------------- */

/* The widths of the buttons, and of them all. */
static int measure_buttons(const char *const *labels, int count, int *widths) {
    int all = (count - 1) * GAP;
    for (int i = 0; i < count; i++) {
        widths[i] = font_width(labels[i], theme()->text_size) + 28;
        if (widths[i] < LEAST_BUTTON) widths[i] = LEAST_BUTTON;
        all += widths[i];
    }
    return all;
}

/* All of these: a text, a box for an answer (or not), and buttons at the
   right, of which number `focus` has the keys if there is no box. The
   button pressed (Enter in the box is the last), or -1. */
static int question(struct ui *owner, const char *title, const char *text, struct ui_widget *box,
                    const char *const *labels, int count, int focus) {
    struct ui ui;
    struct ui_widget words = UI_LABEL_INIT(text), buttons[MOST_BUTTONS];
    int widths[MOST_BUTTONS];
    if (count > MOST_BUTTONS) count = MOST_BUTTONS;
    int all = measure_buttons(labels, count, widths);
    /* As wide as the text, but a long one over several lines. */
    int inner = font_width(text, theme()->text_size) + 1;
    if (inner > 380) inner = 380;
    if (inner < 240) inner = 240;
    if (inner < all) inner = all;
    int lines = ui_label_lines(text, inner), text_h = (lines < 2 ? 2 : lines) * UI_LINE_H;
    if (text_h > 24 * UI_LINE_H) text_h = 24 * UI_LINE_H;
    int width = inner + 2 * MARGIN, y = MARGIN + text_h + GAP;
    int height = y + (box ? BUTTON_H + GAP : 0) + GAP + BUTTON_H + MARGIN;
    if (!open_dialog(&ui, owner, title, width, height)) return -1;
    ui_add(&ui, &words);
    ui_place(&words, MARGIN, MARGIN, inner, text_h);
    if (box) {
        ui_add(&ui, box);
        ui_place(box, MARGIN, y, inner, BUTTON_H);
    }
    int x = width - MARGIN - all;
    for (int i = 0; i < count; i++) {
        buttons[i] = (struct ui_widget)UI_BUTTON_INIT(labels[i]);
        ui_add(&ui, &buttons[i]);
        ui_place(&buttons[i], x, height - MARGIN - BUTTON_H, widths[i], BUTTON_H);
        x += widths[i] + GAP;
    }
    ui_focus(&ui, box ? box : &buttons[focus < count ? focus : count - 1]);
    ui_draw(&ui);
    int answer = -2;
    while (answer == -2) {
        struct ui_action a = ui_wait(&ui, 60000);
        if (cancelled(&a)) answer = -1;
        if (a.kind == UI_ENTERED) answer = count - 1;
        if (a.kind == UI_CLICKED) answer = (int)(a.widget - buttons);
    }
    ui_close(&ui);
    return answer;
}

int dialog_ask(struct ui *owner, const char *title, const char *text, const char *const *buttons, int count) {
    return question(owner, title, text, NULL, buttons, count, count - 1);
}

void dialog_message(struct ui *owner, const char *title, const char *text) {
    question(owner, title, text, NULL, (const char *const[]){ "OK" }, 1, 0);
}

bool dialog_confirm(struct ui *owner, const char *title, const char *text, const char *yes) {
    return question(owner, title, text, NULL, (const char *const[]){ "Cancel", yes }, 2, 0) == 1;
}

bool dialog_input(struct ui *owner, const char *title, const char *text, char *value, size_t size) {
    struct ui_widget box = UI_TEXTBOX_INIT;
    ui_text_set(&box, value);
    box.anchor = 0;                             /* selected: typing replaces it */
    if (question(owner, title, text, &box, (const char *const[]){ "Cancel", "OK" }, 2, 1) != 1) return false;
    snprintf(value, size, "%s", box.text);
    return true;
}

bool dialog_password(struct ui *owner, const char *title, const char *text, char *password, size_t size) {
    struct ui_widget box = UI_TEXTBOX_INIT;
    box.secret = true;
    bool ok = question(owner, title, text, &box, (const char *const[]){ "Cancel", "OK" }, 2, 1) == 1;
    if (ok) snprintf(password, size, "%s", box.text);
    memset(box.text, 0, sizeof(box.text));
    return ok;
}

/* ---- Files ----------------------------------------------------------------------------- */

#define FILES_W 480
#define FILES_H 360
#define MOST_FILES 5000

struct files {
    struct ui ui;
    struct ui_widget where, up, list, name_label, name, note, cancel, go;
    char dir[PATH_MAX];             /* the one we are looking at, from the root */
    char **names;                   /* what is in it: directories end with a '/' */
    int count, room;
    bool saving;
};

static bool is_dir_name(const char *name) {
    return name[strlen(name) - 1] == '/';
}

/* Directories first, then by name. */
static int compare_names(const void *a, const void *b) {
    const char *x = *(char *const *)a, *y = *(char *const *)b;
    if (is_dir_name(x) != is_dir_name(y)) return is_dir_name(x) ? -1 : 1;
    int order = strcasecmp(x, y);
    return order ? order : strcmp(x, y);
}

static void forget_names(struct files *f) {
    for (int i = 0; i < f->count; i++) free(f->names[i]);
    f->count = 0;
}

static bool join(char *out, const char *dir, const char *name) {
    int n = snprintf(out, PATH_MAX, "%s%s%s", dir, strcmp(dir, "/") == 0 ? "" : "/", name);
    return n > 0 && n < PATH_MAX;
}

static bool add_name(struct files *f, const char *name, bool is_dir) {
    if (f->count == f->room) {
        int room = f->room ? 2 * f->room : 64;
        char **bigger = realloc(f->names, (size_t)room * sizeof(*bigger));
        if (bigger == NULL) return false;
        f->names = bigger;
        f->room = room;
    }
    size_t size = strlen(name) + 2;
    char *copy = malloc(size);
    if (copy == NULL) return false;
    snprintf(copy, size, "%s%s", name, is_dir ? "/" : "");
    f->names[f->count++] = copy;
    return true;
}

/* Look at another directory. If it cannot be read, say why and stay. */
static void go_to(struct files *f, const char *path) {
    char real[PATH_MAX], whole[PATH_MAX];
    DIR *d = realpath(path, real) ? opendir(real) : NULL;
    if (d == NULL) {
        f->note.label = strerror(errno);
        return;
    }
    forget_names(f);
    snprintf(f->dir, sizeof(f->dir), "%s", real);
    f->note.label = "";
    struct dirent *e;
    while (f->count < MOST_FILES && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;      /* hidden, and "." and ".." */
        struct stat st;                         /* a link to a directory counts as one */
        bool is_dir = join(whole, f->dir, e->d_name) && stat(whole, &st) == 0 && S_ISDIR(st.st_mode);
        if (!add_name(f, e->d_name, is_dir)) break;
    }
    if (f->count == MOST_FILES) f->note.label = "Only the first 5000 are shown.";
    closedir(d);
    if (f->count > 0) qsort(f->names, (size_t)f->count, sizeof(f->names[0]), compare_names);
    ui_list_set(&f->list, (const char *const *)f->names, f->count);
    f->list.selected = -1;
    if (!f->saving) ui_text_set(&f->name, "");  /* it was a file in the other one */
}

static void go_up(struct files *f) {
    char above[PATH_MAX];
    if (join(above, f->dir, "..")) go_to(f, above);
}

/* What was chosen: the line of the list it was taken from (a long name
   does not fit in the box), or what was typed. False: there is nothing. */
static bool chosen(const struct files *f, char *out) {
    const char *name = ui_text(&f->name);
    if (f->list.selected >= 0) name = f->names[f->list.selected];
    if (name[0] == '\0') return false;
    if (name[0] != '/') return join(out, f->dir, name);
    snprintf(out, PATH_MAX, "%s", name);
    return true;
}

/* Open or Save: true if `path` has the answer. A directory is gone into
   instead. */
static bool take_answer(struct files *f, char *path) {
    char whole[PATH_MAX], question_text[320];
    struct stat st;
    if (!chosen(f, whole)) {
        f->note.label = f->saving ? "Type a name to save it as." : "Choose a file.";
        return false;
    }
    size_t n = strlen(whole);
    while (n > 1 && whole[n - 1] == '/') whole[--n] = '\0';
    bool there = stat(whole, &st) == 0;
    if (there && S_ISDIR(st.st_mode)) {
        go_to(f, whole);
        return false;
    }
    if (!there && (!f->saving || errno != ENOENT)) {
        f->note.label = strerror(errno);
        return false;
    }
    const char *last = strrchr(whole, '/') + 1;
    if (there && f->saving) {
        snprintf(question_text, sizeof(question_text), "\"%.250s\" is already there. Replace it?", last);
        if (!dialog_confirm(&f->ui, "Replace the file?", question_text, "Replace")) return false;
    }
    snprintf(path, PATH_MAX, "%s", whole);
    return true;
}

static bool choose_file(struct ui *owner, const char *title, char *path, bool saving) {
    struct files *f = calloc(1, sizeof(*f));
    if (f == NULL) return false;
    f->saving = saving;
    if (!open_dialog(&f->ui, owner, title, FILES_W, FILES_H)) {
        free(f);
        return false;
    }
    f->where = (struct ui_widget)UI_LABEL_INIT(f->dir);
    f->up = (struct ui_widget)UI_BUTTON_INIT("Up");
    f->list = (struct ui_widget)UI_LIST_INIT;
    f->name_label = (struct ui_widget)UI_LABEL_INIT("Name");
    f->name = (struct ui_widget)UI_TEXTBOX_INIT;
    f->note = (struct ui_widget)UI_LABEL_INIT("");
    f->cancel = (struct ui_widget)UI_BUTTON_INIT("Cancel");
    f->go = (struct ui_widget)UI_BUTTON_INIT(saving ? "Save" : "Open");
    int wide = FILES_W - 2 * MARGIN, low = FILES_H - MARGIN - BUTTON_H, box_y = low - GAP - BUTTON_H;
    struct { struct ui_widget *w; int x, y, width, height; } places[] = {
        { &f->where, MARGIN, 12, wide - 60, BUTTON_H },
        { &f->up, FILES_W - MARGIN - 52, 12, 52, BUTTON_H },
        { &f->list, MARGIN, 12 + BUTTON_H + GAP, wide, box_y - 2 * GAP - BUTTON_H - 12 },
        { &f->name_label, MARGIN, box_y, 50, BUTTON_H },
        { &f->name, MARGIN + 50, box_y, wide - 50, BUTTON_H },
        { &f->note, MARGIN, low, wide - 2 * 84 - GAP, BUTTON_H },
        { &f->cancel, FILES_W - MARGIN - 2 * 84 - GAP, low, 84, BUTTON_H },
        { &f->go, FILES_W - MARGIN - 84, low, 84, BUTTON_H },
    };
    for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
        ui_add(&f->ui, places[i].w);
        ui_place(places[i].w, places[i].x, places[i].y, places[i].width, places[i].height);
    }

    /* Begin where `path` says: a directory, or a file in one. */
    char start[PATH_MAX], file[UI_TEXT_MAX] = "";
    struct stat st;
    snprintf(start, sizeof(start), "%s", path[0] ? path : ".");
    if (stat(start, &st) != 0 || !S_ISDIR(st.st_mode)) {
        char *slash = strrchr(start, '/');
        snprintf(file, sizeof(file), "%s", slash ? slash + 1 : start);
        if (slash == NULL) strcpy(start, ".");
        else if (slash == start) start[1] = '\0';
        else *slash = '\0';
    }
    go_to(f, start);
    if (f->dir[0] == '\0') go_to(f, "/");
    ui_text_set(&f->name, file);
    f->name.anchor = 0;
    ui_focus(&f->ui, saving ? &f->name : &f->list);
    ui_draw(&f->ui);

    bool ok = false;
    for (;;) {
        struct ui_action a = ui_wait(&f->ui, 60000);
        if (cancelled(&a) || (a.kind == UI_CLICKED && a.widget == &f->cancel)) break;
        if (a.kind == UI_SELECTED && !is_dir_name(f->names[a.id])) ui_text_set(&f->name, f->names[a.id]);
        else if (a.kind == UI_CHANGED && a.widget == &f->name) f->list.selected = -1;
        else if ((a.kind == UI_CLICKED && a.widget == &f->up) ||
                 (a.kind == UI_KEY && a.key == '\b' && a.widget == &f->list)) go_up(f);
        else if (a.kind == UI_OPENED || a.kind == UI_ENTERED || (a.kind == UI_CLICKED && a.widget == &f->go)) {
            ok = take_answer(f, path);
            if (ok) break;
        } else if (a.kind == UI_NOTHING) continue;
        ui_draw(&f->ui);
    }
    ui_close(&f->ui);
    forget_names(f);
    free(f->names);
    free(f);
    return ok;
}

bool dialog_open_file(struct ui *owner, const char *title, char *path) {
    return choose_file(owner, title, path, false);
}

bool dialog_save_file(struct ui *owner, const char *title, char *path) {
    return choose_file(owner, title, path, true);
}
