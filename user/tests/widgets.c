/* widgets: a window with every widget of the toolkit (lib/ui.h) and its
   dialogs (lib/dialog.h), to try them and to copy from. The menu opens a
   text file, and saves what is in the text area. Text can be dragged, and so
   can a planet from the list; a file dropped on the text area opens. */
#include "libc.h"
#include "dialog.h"
#include "ui.h"

enum { OPEN = 1, SAVE, ABOUT, QUIT, UNDO, REDO };

static struct ui ui;
static struct ui_menu menus[] = {
    { .title = "File", .items = { "Open...", "Save as...", "Quit" }, .ids = { OPEN, SAVE, QUIT }, .count = 3 },
    { .title = "Edit", .items = { "Undo", "Redo" }, .ids = { UNDO, REDO }, .count = 2 },
    { .title = "Help", .items = { "About" }, .ids = { ABOUT }, .count = 1 },
};
static struct ui_widget area = UI_TEXTAREA_INIT;
static struct ui_widget read_only = UI_CHECKBOX_INIT("Read only", 0);
static struct ui_widget disabled = UI_CHECKBOX_INIT("No slider", 0);
static struct ui_widget radios[] = {
    UI_RADIO_INIT("Slow", 1, 0), UI_RADIO_INIT("Normal", 1, 1), UI_RADIO_INIT("Fast", 1, 0),
};
static struct ui_widget slider = UI_SLIDER_INIT(0, 100, 40);
static struct ui_widget progress = UI_PROGRESS_INIT(100);
/* Two pages: the list on one, and the drop-downs on the other. */
static const char *const pages[] = { "List", "Drop-downs" }, *const sizes[] = { "Small", "Medium", "Large" };
static struct ui_widget tabs = UI_TABS_INIT(pages, 2);
static struct ui_widget list = UI_LIST_INIT;
static struct ui_widget size_label = UI_LABEL_INIT("A few"), size = UI_CHOICE_INIT(sizes, 3);
static struct ui_widget planet_label = UI_LABEL_INIT("Many");
static struct ui_widget name = UI_TEXTBOX_INIT, rename_it = UI_BUTTON_INIT("Rename...");
static struct ui_widget status = UI_LABEL_INIT("Everything the toolkit has. Try the wheel, Tab, and Ctrl+C.");
static char said[160];
static char path[PATH_MAX];

static char planets[8][32] = { "Mercury", "Venus", "Earth", "Mars", "Jupiter", "Saturn", "Uranus", "Neptune" };
static const char *lines[40];
static struct ui_widget planet = UI_CHOICE_INIT(lines, 40);

static void place(void) {
    int right = ui.width - 172, low = ui.height - 32;
    ui_place(&area, 12, 34, right - 24, low - 34 - 40);
    ui_place(&name, 12, low - 32, right - 24 - 100, 28);
    ui_place(&rename_it, right - 12 - 92, low - 32, 92, 28);
    ui_place(&read_only, right, 34, 160, 22);
    ui_place(&disabled, right, 58, 160, 22);
    for (int i = 0; i < 3; i++) ui_place(&radios[i], right, 90 + 24 * i, 160, 22);
    ui_place(&slider, right, 170, 160, 22);
    ui_place(&progress, right, 200, 160, 14);
    ui_place(&tabs, right, 222, 160, 26);
    ui_place(&list, right, 254, 160, low - 254 - 4);
    ui_place(&size_label, right, 256, 50, 26);
    ui_place(&size, right + 54, 256, 106, 26);
    ui_place(&planet_label, right, 290, 50, 26);
    ui_place(&planet, right + 54, 290, 106, 26);
    ui_place(&status, 12, low, ui.width - 24, 28);
    ui_draw(&ui);
}

static void say(const char *format, const char *what) {
    snprintf(said, sizeof(said), format, what);
    status.label = said;
    ui_redraw(&ui, &status);
}

static void open_file(void) {
    FILE *f = fopen(path, "r");
    char *text = calloc(1, UI_AREA_MAX + 1);
    if (f && text) {
        size_t n = fread(text, 1, UI_AREA_MAX, f);
        if (memchr(text, '\0', n)) {
            dialog_message(&ui, "Open a text file", "This is not a text file.");
        } else {
            ui_text_set(&area, text);
            say("Opened %s", path);
            window_title(ui.window, strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
        }
    } else {
        dialog_message(&ui, "Open a text file", strerror(errno));
    }
    if (f) fclose(f);
    free(text);
}

static void save_file(void) {
    if (!dialog_save_file(&ui, "Save as", path)) return;
    FILE *f = fopen(path, "w");
    bool ok = f && fputs(ui_text(&area), f) >= 0;
    if (f && fclose(f) != 0) ok = false;
    if (ok) say("Saved %s", path);
    else dialog_message(&ui, "Save as", strerror(errno));
}

int main(void) {
    if (ui_open(&ui, "Widgets", 560, 400, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "widgets: no desktop (type desktop first)\n");
        return 1;
    }
    for (int i = 0; i < 40; i++) lines[i] = planets[i % 8];
    ui_menus(&ui, menus, 3);
    struct ui_widget *all[] = { &area, &name, &rename_it, &read_only, &disabled, &radios[0], &radios[1], &radios[2],
                                &slider, &progress, &tabs, &list, &size_label, &size, &planet_label, &planet, &status };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) ui_add(&ui, all[i]);
    ui_list_set(&list, lines, 40);
    ui_page(&list, &tabs, 0);
    struct ui_widget *second[] = { &size_label, &size, &planet_label, &planet };
    for (size_t i = 0; i < sizeof(second) / sizeof(second[0]); i++) ui_page(second[i], &tabs, 1);
    ui_text_set(&area, "Text over many lines.\nSelect it with Shift and the arrows, or with the mouse.\n\n"
                       "Gr\xC3\xBC\xC3\x9F" "e, se\xC3\xB1or!\n");
    ui_text_set(&name, planets[0]);
    progress.value = slider.value;
    list.draggable = true;
    area.drops = DRAG_FILES;
    place();
    for (;;) {
        struct ui_action a = ui_wait(&ui, 60000);
        if (a.kind == UI_CLOSED || (a.kind == UI_MENU && a.id == QUIT)) break;
        if (a.kind == UI_RESIZED) place();
        if (a.kind == UI_MENU && a.id == OPEN && dialog_open_file(&ui, "Open a text file", path)) open_file();
        if (a.kind == UI_DRAGGED) {
            const char *line = list.items[a.id];
            drag_start(ui.window, DRAG_TEXT, line, strlen(line), line);
        }
        if (a.kind == UI_DROPPED) {                 /* only the first of several files */
            char *files = drag_take(ui.window, NULL);
            snprintf(path, sizeof(path), "%.*s", files ? (int)strcspn(files, "\n") : 0, files ? files : "");
            free(files);
            open_file();
        }
        if (a.kind == UI_MENU && a.id == SAVE) save_file();
        if (a.kind == UI_MENU && a.id == ABOUT) {
            dialog_message(&ui, "About", "This window shows every widget there is, so that you can try them, and copy "
                                         "from user/tests/widgets.c when you write a program of your own.");
        }
        if (a.kind == UI_MENU && (a.id == UNDO || a.id == REDO) && !ui_text_undo(&area, a.id == REDO)) {
            say(a.id == UNDO ? "Nothing to undo%s" : "Nothing to redo%s", "");
        }
        if (a.kind == UI_MENU) ui_draw(&ui);
        if (a.kind == UI_CHANGED && a.widget == &slider) {
            progress.value = slider.value;
            ui_redraw(&ui, &progress);
        }
        if (a.kind == UI_CHANGED && a.widget == &read_only) area.read_only = read_only.value;
        if (a.kind == UI_CHANGED && a.widget == &disabled) {
            slider.disabled = disabled.value;
            ui_redraw(&ui, &slider);
        }
        if (a.kind == UI_CHANGED && a.widget->kind == UI_RADIO) say("%s it is.", a.widget->label);
        if (a.kind == UI_SELECTED && a.widget->kind == UI_CHOICE) say("%s it is.", a.widget->items[a.id]);
        if (a.kind == UI_SELECTED && a.widget == &list) {
            ui_text_set(&name, list.items[a.id]);
            ui_redraw(&ui, &name);
        }
        if (a.kind == UI_CLICKED && a.widget == &rename_it && list.selected >= 0) {
            char *old = planets[list.selected % 8];
            if (dialog_input(&ui, "Rename", "A new name for this planet:", old, sizeof(planets[0]))) {
                ui_text_set(&name, old);
                ui_redraw(&ui, &list);
                ui_redraw(&ui, &name);
            }
        }
    }
    ui_text_free(&area);
    ui_close(&ui);
    return 0;
}
