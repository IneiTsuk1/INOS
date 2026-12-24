/* Text Editor: one text file in a window, with undo, and find and replace.
   `app run texteditor [FILE]` */
#include "libc.h"
#include "dialog.h"
#include "ui.h"
#include "undo.h"

#define LOW_H   26                      /* the line at the bottom */
#define FIND_H  38                      /* the bar above it, for finding */
#define PAD     8
#define LOOK_MS 250                     /* the cursor may have moved: say where it is */
#define CTRL(c) ((c) & 0x1F)
#define ESCAPE  27

enum { NEW = 1, OPEN, SAVE, SAVE_AS, QUIT, UNDO, REDO, FIND };

static struct ui ui;
static struct ui_menu menus[] = {
    { "File", { "New", "Open...", "Save", "Save as...", "Quit" }, { NEW, OPEN, SAVE, SAVE_AS, QUIT }, 5 },
    { "Edit", { "Undo", "Redo", "Find and replace" }, { UNDO, REDO, FIND }, 3 },
};
static struct ui_widget area = UI_TEXTAREA_INIT, status = UI_LABEL_INIT("");
static struct ui_widget find = UI_TEXTBOX_INIT, change = UI_TEXTBOX_INIT;
static struct ui_widget find_label = UI_LABEL_INIT("Find"), change_label = UI_LABEL_INIT("Replace by");
static struct ui_widget next = UI_BUTTON_INIT("Next"), one = UI_BUTTON_INIT("Replace"), all = UI_BUTTON_INIT("All");
static struct ui_widget *const bar[] = { &find_label, &find, &next, &change_label, &change, &one, &all };
#define BAR ((int)(sizeof(bar) / sizeof(bar[0])))

static char path[PATH_MAX];             /* "": it has no name yet */
static struct timespec saved_at;        /* the file's time when we last read or wrote it */
static bool finding, modified;
static char said[200], note[100];       /* note: the last thing that happened */
static int said_at = -1;

static const char *name_of(const char *file) {
    return strrchr(file, '/') ? strrchr(file, '/') + 1 : file;
}

static void show_title(void) {
    char title[64];
    snprintf(title, sizeof(title), "%s%.50s", modified ? "* " : "", path[0] ? name_of(path) : "New text");
    window_title(ui.window, title);
}

/* Where the cursor is, and what happened. */
static void say(void) {
    const char *text = ui_text(&area), *start = text;
    int line = 1, column = 1;
    for (const char *p; (p = memchr(start, '\n', (size_t)(text + area.cursor - start))) != NULL; start = p + 1) line++;
    for (const char *p = start; p < text + area.cursor; p++) column += (*p & 0xC0) != 0x80;
    snprintf(said, sizeof(said), "Line %d, column %d%s%s", line, column, note[0] ? "   " : "", note);
    status.label = said;
    said_at = area.cursor;
    ui_redraw(&ui, &status);
}

static void tell(const char *what) {
    snprintf(note, sizeof(note), "%s", what);
    say();
}

static void set_modified(bool now) {
    if (now == modified) return;
    modified = now;
    show_title();
}

static void place(void) {
    int low = ui.height - LOW_H - (finding ? FIND_H : 0), y = low + 4, boxes = (ui.width - 2 * PAD - 36 - 78 - 3 * 66 - 4 * PAD) / 2;
    int widths[] = { 36, boxes, 58, 78, boxes, 66, 46 };
    for (int i = 0, x = PAD; i < BAR; x += widths[i++] + PAD) {
        bar[i]->hidden = !finding;
        ui_place(bar[i], x, y, widths[i], 28);
    }
    ui_place(&area, PAD, UI_MENU_BAR_H + 4, ui.width - 2 * PAD, low - UI_MENU_BAR_H - 6);
    ui_place(&status, PAD + 4, ui.height - LOW_H + 2, ui.width - 2 * PAD - 8, LOW_H - 4);
    ui_draw(&ui);
}

/* ---- Files --------------------------------------------------------------------------------- */

static struct timespec time_of(const char *file) {
    struct stat st;
    return stat(file, &st) == 0 ? (struct timespec){ .tv_sec = st.st_mtime } : (struct timespec){ 0 };
}

static bool write_to(const char *file) {
    const char *text = ui_text(&area);
    size_t n = strlen(text);
    FILE *f = fopen(file, "we");
    bool ok = f && fwrite(text, 1, n, f) == n;
    int error = errno;
    if (f && fclose(f) != 0 && ok) {
        ok = false;
        error = errno;
    }
    if (!ok) {
        dialog_message(&ui, "Not saved", strerror(error));
        return false;
    }
    if (file != path) snprintf(path, sizeof(path), "%s", file);
    saved_at = time_of(path);
    set_modified(false);
    show_title();
    tell("Saved");
    return true;
}

static bool save_as(void) {
    char to[PATH_MAX];
    const char *home = getenv("HOME");
    if (path[0]) snprintf(to, sizeof(to), "%s", path);
    else snprintf(to, sizeof(to), "%s/New text.txt", home ? home : "");
    return dialog_save_file(&ui, "Save as", to) && write_to(to);
}

static bool save(void) {
    if (path[0] == '\0') return save_as();
    struct timespec there = time_of(path);
    if (there.tv_sec != 0 && there.tv_sec != saved_at.tv_sec &&
        !dialog_confirm(&ui, "Save", "Another program changed this file since you opened it. Replace it by your text?", "Replace")) return false;
    return write_to(path);
}

/* Before the text goes: true if it is saved, or need not be. */
static bool may_go(void) {
    if (!modified) return true;
    char text[200];
    snprintf(text, sizeof(text), "Save the changes to \"%.100s\"?", path[0] ? name_of(path) : "New text");
    int answer = dialog_ask(&ui, "Not saved yet", text, (const char *const[]){ "Cancel", "Do not save", "Save" }, 3);
    return answer == 1 || (answer == 2 && save());
}

static void set_text(const char *text, const char *file) {
    ui_text_set(&area, text);
    undo_start(text);
    snprintf(path, sizeof(path), "%s", file);
    saved_at = time_of(file);
    modified = false;
    note[0] = '\0';
    show_title();
    say();
    ui_redraw(&ui, &area);
}

static void load(const char *file) {
    struct stat st;
    char *text = NULL;
    const char *problem = NULL;
    int fd = open(file, O_RDONLY | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) {            /* a new file with this name */
        set_text("", file);
        tell("A new file");
        return;
    }
    if (fd < 0 || fstat(fd, &st) < 0) problem = strerror(errno);
    else if (!S_ISREG(st.st_mode)) problem = "This is not a file.";
    else if (st.st_size > UI_AREA_MAX) problem = "This file is too big: 4 MB is the most.";
    else if ((text = malloc((size_t)st.st_size + 1)) == NULL) problem = strerror(errno);
    size_t used = 0;
    for (ssize_t n; problem == NULL && used < (size_t)st.st_size; used += (size_t)n) {
        n = read(fd, text + used, (size_t)st.st_size - used);
        if (n < 0) problem = strerror(errno);
        if (n <= 0) break;
    }
    if (problem == NULL) {
        text[used] = '\0';
        if (strlen(text) != used) problem = "This is not a text file.";
    }
    if (problem) dialog_message(&ui, "Not opened", problem);
    else set_text(text, file);
    free(text);
    if (fd >= 0) close(fd);
}

static void open_other(void) {
    char file[PATH_MAX];
    const char *home = getenv("HOME");
    snprintf(file, sizeof(file), "%s", path[0] ? path : home ? home : "/");
    if (may_go() && dialog_open_file(&ui, "Open", file)) load(file);
}

/* ---- Editing ----------------------------------------------------------------------------------- */

static void changed(void) {
    undo_note(ui_text(&area));
    note[0] = '\0';
    set_modified(true);
    say();
}

static void step(bool redo) {
    int from, to;
    const char *text = undo_step(redo, &from, &to);
    if (text == NULL) {
        tell(redo ? "Nothing to redo" : "Nothing to undo");
        return;
    }
    ui_text_set(&area, text);
    ui_text_select(&area, to, to);
    ui_redraw(&ui, &area);
    set_modified(true);
    tell(redo ? "Redone" : "Undone");
}

/* The next one from `from` on, in small letters or capitals; or NULL. */
static const char *look_for(const char *from, const char *what) {
    size_t n = strlen(what);
    for (const char *p = from; *p; p++) if (tolower((unsigned char)*p) == tolower((unsigned char)*what) && strncasecmp(p, what, n) == 0) return p;
    return NULL;
}

static void find_next(void) {
    const char *text = ui_text(&area), *what = ui_text(&find);
    int from = area.cursor > area.anchor ? area.cursor : area.anchor;
    if (what[0] == '\0') return;
    const char *at = look_for(text + from, what);
    bool again = at == NULL;
    if (again) at = look_for(text, what);
    if (at) ui_text_select(&area, (int)(at - text), (int)(at - text + (ptrdiff_t)strlen(what)));
    ui_redraw(&ui, &area);
    tell(at == NULL ? "It is not in the text" : again ? "From the beginning again" : "");
}

/* What is selected, if it is what we look for. */
static void replace_one(void) {
    const char *text = ui_text(&area), *what = ui_text(&find), *by = ui_text(&change);
    int from = area.cursor < area.anchor ? area.cursor : area.anchor, to = area.cursor + area.anchor - from;
    size_t n = strlen(what), m = strlen(by);
    if (n > 0 && (size_t)(to - from) == n && strncasecmp(text + from, what, n) == 0) {
        size_t length = strlen(text);
        char *new = malloc(length - n + m + 1);
        if (new == NULL) return;
        memcpy(new, text, (size_t)from);
        memcpy(new + from, by, m);
        memcpy(new + (size_t)from + m, text + to, length - (size_t)to + 1);
        ui_text_set(&area, new);
        free(new);
        ui_text_select(&area, from + (int)m, from + (int)m);
        changed();
    }
    find_next();
}

static void replace_all(void) {
    const char *text = ui_text(&area), *what = ui_text(&find), *by = ui_text(&change);
    size_t n = strlen(what), m = strlen(by), count = 0;
    char result[60];
    if (n == 0) return;
    for (const char *p = text; (p = look_for(p, what)) != NULL; p += n) count++;
    size_t size = strlen(text) + count * m - count * n + 1;
    char *new = count > 0 && size <= UI_AREA_MAX ? malloc(size) : NULL, *out = new;
    if (new) {
        for (const char *p; (p = look_for(text, what)) != NULL; text = p + n) {
            memcpy(out, text, (size_t)(p - text));
            out += p - text;
            memcpy(out, by, m);
            out += m;
        }
        strcpy(out, text);
        int cursor = area.cursor;
        ui_text_set(&area, new);
        ui_text_select(&area, cursor, cursor);
        free(new);
        ui_redraw(&ui, &area);
        changed();
    }
    snprintf(result, sizeof(result), "%d replaced", new ? (int)count : 0);
    tell(count == 0 ? "It is not in the text" : result);
}

/* The bar for finding; what is selected in the text goes in it. */
static void show_bar(bool show) {
    finding = show;
    if (show) {
        int from = area.cursor < area.anchor ? area.cursor : area.anchor, to = area.cursor + area.anchor - from;
        char word[UI_TEXT_MAX];
        if (to > from && to - from < UI_TEXT_MAX && !memchr(ui_text(&area) + from, '\n', (size_t)(to - from))) {
            snprintf(word, sizeof(word), "%.*s", to - from, ui_text(&area) + from);
            ui_text_set(&find, word);
        }
        find.anchor = 0;
        find.cursor = (int)strlen(find.text);
    }
    place();
    ui_focus(&ui, show ? &find : &area);
}

/* ---- The window -------------------------------------------------------------------------------- */

/* False: the window closes. */
static bool do_it(int id) {
    if (id == NEW && may_go()) set_text("", "");
    if (id == OPEN) open_other();
    if (id == SAVE) save();
    if (id == SAVE_AS) save_as();
    if (id == UNDO || id == REDO) step(id == REDO);
    if (id == FIND) show_bar(true);
    return id != QUIT || !may_go();
}

static bool press_key(int key, int modifiers) {
    if (key == CTRL('S')) return do_it(modifiers & INPUT_SHIFT ? SAVE_AS : SAVE);
    if (key == CTRL('Z')) return do_it(modifiers & INPUT_SHIFT ? REDO : UNDO);
    if (key == CTRL('Y')) return do_it(REDO);
    if (key == CTRL('O')) return do_it(OPEN);
    if (key == CTRL('N')) return do_it(NEW);
    if (key == CTRL('F')) return do_it(FIND);
    if (key == CTRL('Q')) return do_it(QUIT);
    if (key == ESCAPE && finding) show_bar(false);
    return true;
}

static void dropped(void) {                     /* the first file of those */
    char *files = drag_take(ui.window, NULL), file[PATH_MAX];
    snprintf(file, sizeof(file), "%.*s", files ? (int)strcspn(files, "\n") : 0, files ? files : "");
    free(files);
    if (file[0] && may_go()) load(file);
}

int main(int argc, char **argv) {
    char real[PATH_MAX];
    if (ui_open(&ui, "Text Editor", 680, 480, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "texteditor: no desktop\n");
        return 1;
    }
    ui_menus(&ui, menus, 2);
    ui_add(&ui, &area);
    for (int i = 0; i < BAR; i++) ui_add(&ui, bar[i]);
    ui_add(&ui, &status);
    area.drops = DRAG_FILES;
    place();
    if (argc > 1) load(realpath(argv[1], real) ? real : argv[1]);
    else set_text("", "");
    for (bool on = true; on; ) {
        struct ui_action a = ui_wait(&ui, LOOK_MS);
        if (a.kind == UI_CLOSED) on = !may_go();
        if (a.kind == UI_RESIZED) place();
        if (a.kind == UI_MENU) on = do_it(a.id);
        if (a.kind == UI_KEY) on = press_key(a.key, a.modifiers);
        if (a.kind == UI_CHANGED && a.widget == &area) changed();
        if (a.kind == UI_ENTERED || (a.kind == UI_CLICKED && a.widget == &next)) find_next();
        if (a.kind == UI_CLICKED && a.widget == &one) replace_one();
        if (a.kind == UI_CLICKED && a.widget == &all) replace_all();
        if (a.kind == UI_DROPPED) dropped();
        if (area.cursor != said_at) say();
    }
    ui_text_free(&area);
    ui_close(&ui);
    return 0;
}
