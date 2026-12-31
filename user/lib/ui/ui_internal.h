/* What the toolkit's files share: ui.c (windows, and most widgets) and
   ui_text.c (text boxes and text areas), ui_icons.c and ui_menu.c. Programs include ui.h. */
#pragma once
#include "ui.h"
#include "canvas.h"
#include "font.h"
#include "theme.h"
#include "utf8.h"

/* Not for programs: libinos.so keeps these names to itself. */
#pragma GCC visibility push(hidden)
/* Icons (ui_icons.c). */
void ui_icons_draw(struct canvas *c, const struct ui_widget *w, bool focused);
int ui_icons_rows(const struct ui_widget *w);           /* in all, */
int ui_icons_rows_shown(const struct ui_widget *w);     /* and in view */
int ui_icons_at(const struct ui_widget *w, int x, int y);       /* the item there, or -1 */
/* A click on an item, or on none (-1). False: it is one of several chosen
   ones, and stays so until it is clear that they are not dragged. */
bool ui_icons_press(struct ui_widget *w, int item, int modifiers);
/* A key: false if it means nothing there. */
bool ui_icons_key(struct ui_widget *w, int key, int modifiers);

/* Menus (ui_menu.c). ui->open_menu is the number of one on the menu bar, or: */
#define UI_MENU_POPUP  1000         /* one that ui_popup opened */
#define UI_MENU_CHOICE 1001         /* no menu, but the list of a drop-down (ui.c) */
void ui_menu_draw_bar(struct ui *ui);
void ui_menu_draw(struct ui *ui);                   /* the open one */
void ui_menu_close(struct ui *ui);                  /* the caller draws */
struct ui_action ui_menu_mouse(struct ui *ui, int x, int y, bool pressed);
void ui_menu_close_sub(struct ui *ui);              /* the one beside it; and draw */
/* A key while a menu is open. False: it is not for menus, and this one has closed. */
bool ui_menu_key(struct ui *ui, int key, struct ui_action *out);

#define UI_BAR_W 12                 /* a scroll bar, inside a list or a text area */

void ui_text_draw(struct canvas *c, struct ui_widget *w, bool focused);

/* A key for the text. False if it means nothing there. */
bool ui_text_key(struct ui *ui, struct ui_widget *w, int key, int modifiers);

/* The mouse went down at (x, y), in the window; `more`: from the cursor to
   there is selected. */
void ui_text_press(struct ui_widget *w, int x, int y, bool more);
void ui_text_select_word(struct ui_widget *w);
int ui_text_at(const struct ui_widget *w, int x, int y);       /* the place there */

/* Dragging text: is the place `at` in the selected part? Hand that part to
   the desktop. Put what was dropped at `at`; `move`: it is our own selected
   part, which goes from where it was. */
bool ui_text_in_selection(const struct ui_widget *w, int at);
bool ui_text_drag(struct ui *ui, const struct ui_widget *w);
void ui_text_drop(struct ui_widget *w, int at, const char *text, size_t length, bool move);
bool ui_text_can_edit(const struct ui_widget *w);
void ui_text_forget(struct ui_widget *w);           /* there is nothing to take back */

/* What was pasted. */
void ui_text_paste(struct ui_widget *w, const char *text, size_t length);

int ui_text_lines(const struct ui_widget *w);       /* a text area's */
int ui_text_rows(const struct ui_widget *w);        /* how many it shows */
#pragma GCC visibility pop
