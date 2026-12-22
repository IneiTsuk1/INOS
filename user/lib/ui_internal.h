/* What the toolkit's files share: ui.c (windows, and most widgets) and
   ui_text.c (text boxes and text areas). Programs include ui.h. */
#pragma once
#include "ui.h"
#include "canvas.h"
#include "font.h"
#include "theme.h"
#include "utf8.h"

#define UI_BAR_W 12                 /* a scroll bar, inside a list or a text area */

void ui_text_draw(struct canvas *c, struct ui_widget *w, bool focused);

/* A key for the text. False if it means nothing there. */
bool ui_text_key(struct ui *ui, struct ui_widget *w, int key, int modifiers);

/* The mouse went down at (x, y), in the window; `more`: from the cursor to
   there is selected. */
void ui_text_press(struct ui_widget *w, int x, int y, bool more);
void ui_text_select_word(struct ui_widget *w);

/* What was pasted. */
void ui_text_paste(struct ui_widget *w, const char *text, size_t length);

int ui_text_lines(const struct ui_widget *w);       /* a text area's */
int ui_text_rows(const struct ui_widget *w);        /* how many it shows */
