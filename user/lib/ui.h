/* A small toolkit for windows on the desktop (item 65): labels, buttons,
   text boxes and areas, lists, drop-downs, tabs, check boxes, radio
   buttons, sliders, progress bars and a menu bar, drawn straight into the window's shared
   pixels (window_map), showing only what changed. Ready-made dialogs, such
   as for choosing a file, are in dialog.h.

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

   Tab moves the keys from widget to widget, and Shift+Tab back; Enter
   presses a button or opens a list's item; Space changes a check box, and
   the arrows a slider or the choice among radio buttons. Clicking a widget
   gives it the keys. In text: Shift with the arrows (or dragging) selects,
   and Ctrl+C, X, V and A copy, cut, paste and select all; Ctrl+Z takes a
   change back, and Ctrl+Y (or Ctrl+Shift+Z) makes it again. The wheel
   scrolls the list or text under the pointer.

   A drop-down (UI_CHOICE) shows the chosen one of its `items`; a click,
   Enter or Space drops the list down, and the arrows or a letter choose
   without that. In a menu the arrows move, Enter picks and Esc closes. Tabs (UI_TABS) choose a page with a click or the arrows,
   and Ctrl+Tab and Ctrl+Shift+Tab do it from any widget of the window (a
   window without tabs gets them as UI_KEY).
   Which widgets are on a page: ui_page. Both give UI_SELECTED.

   A card (UI_CARD) is a part of the window for one thing: an icon, a title and a
   `note` under it. With `opens` all of it is a button, with an arrow. Without, the
   program puts widgets on it, which it adds after the card, and `max` pixels at the
   right stay free of text for them. A switch (UI_SWITCH) is a check box for what
   happens at once, and has no words of its own: put it on a card.

   Selected text can be dragged to another place, box or window: within one
   text it moves (with Ctrl it is copied). For more than text: a list with
   `draggable` gives UI_DRAGGED when a line is dragged away, and the program
   says what that is with drag_start(ui.window, ...). A drawing can be `draggable`
   too: `x`, `y` say where the button went down. A widget that takes
   the kinds in `drops` gives UI_DROPPED; then drag_take(ui.window, ...). */
#pragma once
#include "libc.h"
#include "gui.h"

#define UI_MAX_WIDGETS 96
#define UI_TEXT_MAX    256
#define UI_AREA_MAX    (4 << 20)   /* bytes in a text area */
#define UI_MENU_BAR_H  22          /* the menu bar's height, when there is one */
#define UI_LINE_H      18          /* one line of a list */

enum ui_kind { UI_LABEL, UI_BUTTON, UI_TEXTBOX, UI_LIST, UI_CHECKBOX, UI_RADIO, UI_SLIDER, UI_PROGRESS, UI_TEXTAREA, UI_ICONS,
               UI_DRAWING, UI_CHOICE, UI_TABS, UI_SWITCH, UI_CARD };

/* How UI_ICONS shows its items. */
enum ui_view {
    UI_VIEW_GRID,                  /* big icons, the names under them */
    UI_VIEW_ROWS,                  /* a line each: a small icon, the name, and `notes` */
    UI_VIEW_SIDE,                  /* the places at the side of a window: no box */
};

struct canvas;
struct undo;

struct ui_widget {
    enum ui_kind kind;
    int x, y, w, h;                /* in the window, set with ui_place */
    const char *label;             /* labels (over several lines if they are high enough),
                                      buttons, check boxes and radio buttons;
                                      text boxes: what shows while they are empty, or NULL */
    char text[UI_TEXT_MAX];        /* text boxes: what is typed (ui_text) */
    int cursor;                    /* text: where the next character goes, a byte position */
    int anchor;                    /* text: from here to the cursor is selected */
    char *area;                    /* text areas: ui_text, on the heap (ui_text_free) */
    int area_length, area_room;
    int left, want_x;              /* text: pixels scrolled away; where Up and Down aim */
    const char *const *items;      /* lists, icons, drop-downs and tabs: the lines, `count` of them */
    int count, selected, top;      /* lists: the chosen line, and the first shown (text areas and drawings too) */
    const char *icon;              /* buttons: a small icon in the place of the label. Cards too;
                                      text boxes: at the right while they are empty */
    bool words;                    /* buttons with an icon: show the label beside it */
    const char *note;              /* cards: what stands under the label, or NULL */
    bool opens;                    /* cards: a click gives UI_CLICKED; buttons with `words`: an arrow
                                      says that a menu opens (ui_popup_under) */
    int size;                      /* labels of one line: another text size than the theme's; or 0 */
    uint32_t colour;               /* radio buttons: they are to choose this colour; or 0 */
    enum ui_view view;             /* icons: */
    const char *const *icons;      /* the name of each item's icon (icon.h) */
    const char *const *notes;      /* rows: what stands at the right of each; or NULL.
                                      A '\t' in it starts the next of equal columns */
    bool bare;                     /* icons: no box around them, and what is chosen is only tinted */
    int notes_w;                   /* icons in rows: the room at the right for the notes; or 0: the usual */
    bool *marks;                   /* `count` of them: several can be chosen; or NULL */
    bool pressed;                  /* a button held down */
    int value, min, max;           /* sliders and progress bars; check boxes, switches and radio
                                      buttons: 1 if it is on */
    int group;                     /* radio buttons: only one with this number is on */
    int drops;                     /* what can be dropped on it: DRAG_TEXT | DRAG_FILES ... */
    bool drop_anywhere;            /* or beside it: it is for the whole window */
    int drop_at;                   /* text: something is over it, and would go to this place + 1;
                                      drawings: it is over this `x` + 1, or beside it (their width + 1) */
    void (*draw)(struct canvas *c, const struct ui_widget *w);     /* drawings: draw it, all of `c` */
    bool draggable;                /* lists: a line can be dragged away; drawings: a part */
    bool over;                     /* it stands on top of others, for a while, such as the box for a
                                      new name; add it before those. When it loses the keys: UI_LEFT */
    bool secret;                   /* text boxes: show stars, for a password */
    bool read_only;                /* text: it can be selected and copied, not changed */
    bool edited;                   /* text: a key changed it */
    struct undo *undo;             /* text: what can be taken back */
    const struct ui_widget *tabs;  /* it is only there while page `page` of these is chosen; or NULL */
    int page;
    bool disabled;                 /* dim, and takes no keys or mouse */
    bool hidden;
};

#define UI_LABEL_INIT(text)   { .kind = UI_LABEL, .label = (text) }
#define UI_BUTTON_INIT(text)  { .kind = UI_BUTTON, .label = (text) }
#define UI_TEXTBOX_INIT       { .kind = UI_TEXTBOX }
#define UI_LIST_INIT          { .kind = UI_LIST, .selected = -1 }
#define UI_CHECKBOX_INIT(text, on)      { .kind = UI_CHECKBOX, .label = (text), .value = (on) }
#define UI_RADIO_INIT(text, number, on) { .kind = UI_RADIO, .label = (text), .group = (number), .value = (on) }
#define UI_SWITCH_INIT(on)              { .kind = UI_SWITCH, .value = (on) }
#define UI_CARD_INIT(name, title, words)       { .kind = UI_CARD, .icon = (name), .label = (title), .note = (words) }
#define UI_CARD_OPENS_INIT(name, title, words) { .kind = UI_CARD, .icon = (name), .label = (title), .note = (words), .opens = true }
#define UI_SLIDER_INIT(least, most, now)   { .kind = UI_SLIDER, .min = (least), .max = (most), .value = (now) }
#define UI_PROGRESS_INIT(most)          { .kind = UI_PROGRESS, .max = (most) }
#define UI_ICON_BUTTON_INIT(name, text) { .kind = UI_BUTTON, .icon = (name), .label = (text) }
#define UI_ICONS_INIT(how)              { .kind = UI_ICONS, .view = (how), .selected = -1 }
#define UI_TEXTAREA_INIT                { .kind = UI_TEXTAREA, .want_x = -1 }
#define UI_CHOICE_INIT(lines, number)   { .kind = UI_CHOICE, .items = (lines), .count = (number) }
#define UI_TABS_INIT(titles, number)    { .kind = UI_TABS, .items = (titles), .count = (number) }

/* The program draws this one itself (canvas.h), and gets UI_CLICKED
   (at `x`, `y`; and so do UI_CONTEXT and UI_DROPPED), UI_PULLED, UI_WHEEL and UI_KEY for it.
   If what it shows is `max` pixels high, and that is more than fits, it has a
   scroll bar: `top` is the first row to draw, which the bar changes. */
#define UI_DRAWING_INIT(how)            { .kind = UI_DRAWING, .draw = (how) }

/* A menu on the menu bar, or one that pops up: a title, and items; each item
   has a number the program chose, which ui_wait gives back when it is picked.

   All after `count` may be left out. A `roomy` menu has higher lines, with room
   for an icon, a tick, and at the right the keys that do the same; the first
   `strip` items stand beside each other at the top, the icon over the words. An
   item with one of `subs` opens that menu beside it (which has none itself). */
#define UI_MENU_ITEMS 16
struct ui_menu {
    const char *title;
    const char *items[UI_MENU_ITEMS];
    int ids[UI_MENU_ITEMS];
    int count;
    bool roomy;                    /* the rest is only for such a menu: */
    int strip;
    const char *icons[UI_MENU_ITEMS];              /* by name (icon.h), or NULL */
    const char *keys[UI_MENU_ITEMS];               /* "Ctrl+C", or NULL */
    const struct ui_menu *subs[UI_MENU_ITEMS];
    bool ticks[UI_MENU_ITEMS];
    bool lines[UI_MENU_ITEMS];                     /* a line above it */
    bool dim[UI_MENU_ITEMS];                       /* it cannot be picked now */
};

struct ui {
    int window, width, height;
    uint32_t *pixels;
    bool clear;                    /* a panel's (panel.h): nothing is behind the widgets */
    int64_t keys_since_ms;         /* CLOCK_MONOTONIC: when the window got the keys */
    struct ui_widget *widgets[UI_MAX_WIDGETS];
    int count, focus;              /* focus: the widget with the keys, or -1 */
    struct ui_menu *menus;         /* the menu bar (ui_menus), or NULL */
    int menu_count, open_menu;     /* open_menu: the dropped-down menu, or -1 */
    const struct ui_menu *popup;   /* ui_popup's, while it is open, */
    int popup_x, popup_y;          /* and where */
    int menu_line;                 /* the item under the pointer or chosen with the arrows, or -1 */
    const struct ui_menu *sub;     /* the menu beside that item, while it is open, */
    int sub_x, sub_y, sub_line;    /* where, and its own item */
    struct ui_widget *choice;      /* the drop-down whose list is open (then open_menu is not -1), */
    struct ui_widget drop_list;    /* and that list */
    int held;                      /* the widget a mouse button went down on, or -1 */
    bool on_bar;                   /* on its scroll bar; */
    int bar_grab;                  /* and this far below the top of its knob */
    int last_buttons;
    int64_t last_click_ms;         /* for double clicks on lists */
    int last_click_line;
    int last_click_x, last_click_y;
    int press_x, press_y;          /* where the mouse button went down */
    bool may_drag;                 /* that was on selected text */
    bool may_choose;               /* or on one of several chosen icons: if it is only a click,
                                      that one stays chosen alone */
    struct ui_widget *dragged;     /* the text that is being dragged is this one's */
    struct ui_widget *drop_on;     /* what is dragged is over this one, which takes it */
};

enum ui_action_kind {
    UI_NOTHING,                    /* the time ran out, or nothing for the program */
    UI_CLICKED,                    /* a button was pressed */
    UI_ENTERED,                    /* Enter in a text box */
    UI_SELECTED,                   /* a list's chosen line changed, a drop-down's, or the tab */
    UI_OPENED,                     /* a list's line was double-clicked, or Enter */
    UI_MENU,                       /* a menu item was picked: `id` */
    UI_CHANGED,                    /* text was edited, or a check box, switch, radio button or slider
                                      changed: its `value` is `id`. Text: `id` is -1 if Ctrl+Z
                                      took a change back, 1 if one was made again, or else 0 */
    UI_RESIZED,                    /* the window has a new size: place the widgets again */
    UI_KEY,                        /* a key no widget took: `key`. Ctrl+Z too, when the text with
                                      the keys has nothing to take back */
    UI_CLOSED,                     /* the close box */
    UI_DRAGGED,                    /* line `id` of a list is dragged away: drag_start */
    UI_THEME,                      /* the user chose other colours, and everything was drawn again */
    UI_DROPPED,                    /* something was dropped on `widget`: `id` is its kind; on
                                      icons, `key` is the item, or -1 */
    UI_CONTEXT,                    /* the right mouse button on `widget` (NULL: beside them all):
                                      `id` is the item of a list or icons, now chosen, or -1.
                                      ui_popup shows a menu there */
    UI_PASTED,                     /* the answer to clipboard_ask, when no text has the keys:
                                      clipboard_take(ui.window, ...). `id`: 1 for files that were
                                      cut (clipboard_cut) */
    UI_PULLED,                     /* the mouse moved with its button down on a drawing: by `x`, `y` */
    UI_WHEEL,                      /* the wheel, `id` steps (down: more than 0), with the pointer
                                      at `x`, `y` of a drawing */
    UI_LEFT,                       /* `widget`, which is `over` others, has the keys no more, and nothing
                                      else happened. If something did, that comes instead */
    UI_DRAG_ENDED,                 /* what the program dragged: `key` is 1 if a window took it; `id` is its
                                      kind, or 0 if Esc ended it */
};

struct ui_action {
    enum ui_action_kind kind;
    struct ui_widget *widget;
    int id, key;
    int modifiers;                 /* with UI_KEY and UI_DROPPED: INPUT_SHIFT, INPUT_CTRL ... */
    int x, y;
};

/* Open a window (flags: WINDOW_RESIZABLE) and map its pixels. -1 if
   there is no desktop. */
int ui_open(struct ui *ui, const char *title, int width, int height, int flags);
/* The same for a dialog of `owner` (window_dialog in inos.h). */
int ui_open_dialog(struct ui *ui, struct ui *owner, const char *title, int width, int height, int flags);
void ui_close(struct ui *ui);

void ui_add(struct ui *ui, struct ui_widget *w);
void ui_place(struct ui_widget *w, int x, int y, int width, int height);
void ui_menus(struct ui *ui, struct ui_menu *menus, int count);

/* Draw everything, or one widget (after changing it), and show it. */
void ui_draw(struct ui *ui);
void ui_redraw(struct ui *ui, struct ui_widget *w);

/* Give a list new lines (it keeps nothing: `items` must stay valid). */
void ui_list_set(struct ui_widget *list, const char *const *items, int count);

/* The same for icons: `icons`, and `notes` and `marks` or NULL. */
void ui_icons_set(struct ui_widget *w, const char *const *items, const char *const *icons,
                  const char *const *notes, bool *marks, int count);
/* Icons in rows: where the notes begin, from the left of the window: for titles
   over them. */
int ui_icons_notes_x(const struct ui_widget *w);
/* Where the name of an item is in the window, all the room it has, and in `text` how wide
   it is itself. False: it is not in view. */
bool ui_icons_name(const struct ui_widget *w, int item, int *x, int *y, int *width, int *height, int *text);
/* Choose one item of a list or icons, and scroll to it; -1: none. Or of a
   drop-down or tabs. */
void ui_choose(struct ui_widget *w, int item);

/* Show a menu where the mouse button went down last (after UI_CONTEXT).
   UI_MENU says what was picked. `menu` must stay valid until then. */
void ui_popup(struct ui *ui, const struct ui_menu *menu);
/* How large a menu is; a roomy one has a shadow of UI_MENU_SHADOW pixels around it. */
void ui_menu_size(const struct ui_menu *menu, int *width, int *height);
#define UI_MENU_SHADOW 6
/* The same under a widget, such as a button with an arrow. */
void ui_popup_under(struct ui *ui, const struct ui_menu *menu, const struct ui_widget *w);

/* Put a widget on a page of `tabs`, from 0: it is hidden while another is
   chosen. `tabs` can be on a page of others. The program adds and places the
   widget as any other. */
void ui_page(struct ui_widget *w, const struct ui_widget *tabs, int page);

/* Give a widget the keys. */
void ui_focus(struct ui *ui, const struct ui_widget *w);

/* The text of a text box or area, and setting it: then there is nothing to
   take back. */
const char *ui_text(const struct ui_widget *w);
void ui_text_set(struct ui_widget *w, const char *text);
/* Select from one byte position to another, and scroll there: the cursor is
   at `to`. */
void ui_text_select(struct ui_widget *w, int from, int to);
/* Put `text` in the place of what is between two byte positions, as if the
   user did it: Ctrl+Z takes it back. The cursor goes after it. */
void ui_text_replace(struct ui_widget *w, int from, int to, const char *text);
/* What Ctrl+Z does, or (redo) Ctrl+Y: for a menu. Then ui_redraw. False if
   there is nothing to take back, or to make again. */
bool ui_text_undo(struct ui_widget *w, bool redo);
/* Free a text area's text: when the window closes. */
void ui_text_free(struct ui_widget *area);

/* How many lines `text` takes when it is `width` pixels wide: a label
   that shows it all is that many times UI_LINE_H high. */
int ui_label_lines(const char *text, int width);

/* Wait up to ms for something to happen. */
struct ui_action ui_wait(struct ui *ui, uint64_t ms);
