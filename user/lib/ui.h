/* A small toolkit for windows on the desktop (item 65): labels, buttons,
   one-line text boxes, lists and a menu bar, drawn straight into the
   window's shared pixels (window_map), showing only what changed.

   A program makes a struct ui with ui_open, adds widgets (each a struct
   ui_widget it owns, placed with ui_place), and then loops on ui_wait,
   which handles the mouse and keys and says what happened:

       struct ui ui;
       struct ui_widget ok = UI_BUTTON_INIT("OK");
       ui_open(&ui, "Hello", 300, 120, 0);
       ui_add(&ui, &ok);
       ui_place(&ok, 20, 20, 80, 28);
       ui_draw(&ui);
       for (;;) {
           struct ui_action a = ui_wait(&ui, 1000);
           if (a.kind == UI_CLOSED || (a.kind == UI_CLICKED && a.widget == &ok)) break;
       }
       ui_close(&ui);

   Tab moves the keys from widget to widget; Enter presses a button or
   opens a list's item. Clicking a widget gives it the keys. */
#pragma once
#include "libc.h"
#include "gui.h"

#define UI_MAX_WIDGETS 32
#define UI_TEXT_MAX    128
#define UI_MENU_BAR_H  22          /* the menu bar's height, when there is one */
#define UI_LINE_H      18          /* one line of a list */

enum ui_kind { UI_LABEL, UI_BUTTON, UI_TEXTBOX, UI_LIST };

struct ui_widget {
    enum ui_kind kind;
    int x, y, w, h;                /* in the window, set with ui_place */
    const char *label;             /* labels and buttons */
    char text[UI_TEXT_MAX];        /* text boxes: what is typed */
    int cursor;                    /* text boxes: where the next character goes */
    const char *const *items;      /* lists: the lines, `count` of them */
    int count, selected, top;      /* lists: the chosen line, and the first shown */
    bool pressed;                  /* a button held down */
    bool secret;                   /* text boxes: show stars, for a password */
    bool hidden;
};

#define UI_LABEL_INIT(text)   { .kind = UI_LABEL, .label = (text) }
#define UI_BUTTON_INIT(text)  { .kind = UI_BUTTON, .label = (text) }
#define UI_TEXTBOX_INIT       { .kind = UI_TEXTBOX }
#define UI_LIST_INIT          { .kind = UI_LIST, .selected = -1 }

/* A menu on the menu bar: a title, and items; each item has a number
   the program chose, which ui_wait gives back when it is picked. */
#define UI_MENU_ITEMS 8
struct ui_menu {
    const char *title;
    const char *items[UI_MENU_ITEMS];
    int ids[UI_MENU_ITEMS];
    int count;
};

struct ui {
    int window, width, height;
    uint32_t *pixels;
    struct ui_widget *widgets[UI_MAX_WIDGETS];
    int count, focus;              /* focus: the widget with the keys, or -1 */
    struct ui_menu *menus;         /* the menu bar (ui_menus), or NULL */
    int menu_count, open_menu;     /* open_menu: the dropped-down menu, or -1 */
    int held;                      /* the widget a mouse button went down on, or -1 */
    int last_buttons;
    int64_t last_click_ms;         /* for double clicks on lists */
    int last_click_line;
};

enum ui_action_kind {
    UI_NOTHING,                    /* the time ran out, or nothing for the program */
    UI_CLICKED,                    /* a button was pressed */
    UI_ENTERED,                    /* Enter in a text box */
    UI_SELECTED,                   /* a list's chosen line changed */
    UI_OPENED,                     /* a list's line was double-clicked, or Enter */
    UI_MENU,                       /* a menu item was picked: `id` */
    UI_RESIZED,                    /* the window has a new size: place the widgets again */
    UI_KEY,                        /* a key no widget took: `key` */
    UI_CLOSED,                     /* the close box */
};

struct ui_action {
    enum ui_action_kind kind;
    struct ui_widget *widget;
    int id, key;
};

/* Open a window (flags: WINDOW_RESIZABLE) and map its pixels. -1 if
   there is no desktop. */
int ui_open(struct ui *ui, const char *title, int width, int height, int flags);
void ui_close(struct ui *ui);

void ui_add(struct ui *ui, struct ui_widget *w);
void ui_place(struct ui_widget *w, int x, int y, int width, int height);
void ui_menus(struct ui *ui, struct ui_menu *menus, int count);

/* Draw everything, or one widget (after changing it), and show it. */
void ui_draw(struct ui *ui);
void ui_redraw(struct ui *ui, struct ui_widget *w);

/* Give a list new lines (it keeps nothing: `items` must stay valid). */
void ui_list_set(struct ui_widget *list, const char *const *items, int count);

/* Give a widget the keys. */
void ui_focus(struct ui *ui, const struct ui_widget *w);

/* Set a text box's text. */
void ui_text_set(struct ui_widget *box, const char *text);

/* Wait up to ms for something to happen. */
struct ui_action ui_wait(struct ui *ui, uint64_t ms);
