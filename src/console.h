#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "limine.h"
#include "gfx.h"

/* `quiet`: start paused (console_pause), so what is printed while booting is
   kept but not shown. */
void console_init(struct limine_framebuffer *fb, bool quiet);
void console_putc(char c);
void console_clear(void);

/* Start an empty page, as console_clear does, but keep what was printed
   before: scrolling back still shows it. */
void console_new_page(void);

/* How many characters fit on one line, and how many lines on the screen. */
uint64_t console_columns(void);
uint64_t console_rows(void);

/* Look back through earlier output: move the view `lines` further back
   (negative: towards the live screen). New output jumps back to live. */
void console_scroll_view(int64_t lines);

/* Show or hide a block cursor where the next character will go. */
void console_show_cursor(bool show);

/* For full-screen programs such as the editor (step 29). */

/* Draw `c` in the cell at (column, row), with the colours swapped if
   `inverted`. Never moves the cursor or scrolls. */
void console_draw_at(uint64_t column, uint64_t row, char c, bool inverted);

/* Put the cursor (where the next character goes) at (column, row). */
void console_move_cursor(uint64_t column, uint64_t row);

/* Stop drawing while graphics own the screen (step 52), or start again
   and draw everything. Text printed meanwhile is kept, and shows then. */
void console_pause(bool pause);

/* Draw into `target`, such as a window's canvas, instead of the screen
   (step 55); NULL goes back to the whole screen. */
void console_set_target(const struct canvas *target);

/* For a kernel that is about to halt: put the text on the whole screen,
   whoever has it now, so its last message can be read. */
void console_take_over(void);

/* A number that grows whenever the console changes pixels, so the desktop
   can tell when to show its window again. */
uint64_t console_changes(void);

