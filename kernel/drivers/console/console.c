#include <stdint.h>
#include <stdbool.h>
#include "console.h"
#include "string.h"
#include "font.h"
#include "lock.h"
#include "gfx.h"

/* Each character cell is one glyph of the 8x16 font (item 64). */
#define CHAR_W  FONT_W
#define CHAR_H  FONT_H

#define FOREGROUND 0x00E5E7EB   /* light grey */
#define BACKGROUND 0x001E3A8A   /* dark blue  */

/* The screen we draw on. */
static struct {
    uint8_t *address;
    uint64_t width, height;         /* in pixels */
    uint64_t pitch;                 /* bytes from one row to the next */
} screen;
static uint64_t columns, rows;      /* how many characters fit         */
static uint64_t cursor_x, cursor_y; /* where the next character goes   */
static bool ready = false;
static bool cursor_wanted;          /* console_show_cursor(true) was called */
static bool cursor_drawn;           /* the cursor's cell is inverted now    */
static bool paused;                 /* graphics own the screen (step 52):
                                       keep the text, draw no pixels       */

/* Scrollback (step 34): every character on the screen is also kept as
   text, in a ring of SCROLLBACK lines, so earlier output can be drawn
   again. Lines are numbered from the start; line n is kept in
   text[n % SCROLLBACK]. The screen shows lines top .. top + rows - 1. */
#define SCROLLBACK  1000
#define MAX_COLUMNS 240             /* 1920 pixels of 8-pixel characters */
#define INVERTED    0x100           /* a cell drawn with swapped colours */
static uint16_t text[SCROLLBACK][MAX_COLUMNS];
static uint64_t top;                /* the line number of screen row 0     */
static uint64_t looking_back;       /* lines scrolled back; 0 = live view  */
static uint64_t oldest;             /* the first line you may scroll back to:
                                       clear moves it, so what was cleared
                                       stays gone                          */
/* kprintf holds print_lock, but the line editor and the editor draw
   directly, maybe on another CPU: one lock for all console changes. */
static struct lock console_lock;

static uint16_t *text_line(uint64_t line) {
    return text[line % SCROLLBACK];
}

/* Address of the first pixel of row y. */
static uint32_t *pixel_row(uint64_t y) {
    return (uint32_t *)(screen.address + y * screen.pitch);
}

static void fill_rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h, uint32_t colour) {
    if (paused) return;
    for (uint64_t row = y; row < y + h; row++) {
        uint32_t *line = pixel_row(row);
        for (uint64_t col = x; col < x + w; col++) line[col] = colour;
    }
}

/* Draw character c in the text cell at (cx, cy), in the given colours. */
static void draw_char_in(char c, uint64_t cx, uint64_t cy, uint32_t fg, uint32_t bg) {
    if (paused) return;
    const uint8_t *glyph = font_glyph(c);
    for (int gy = 0; gy < CHAR_H; gy++) {
        uint32_t *p = pixel_row(cy * CHAR_H + gy) + cx * CHAR_W;
        uint8_t bits = glyph[gy];
        /* Bit 7 of each byte is the leftmost pixel of that row. */
        for (int gx = 0; gx < CHAR_W; gx++) p[gx] = (bits << gx) & 0x80 ? fg : bg;
    }
}

static void draw_char(char c, uint64_t cx, uint64_t cy) {
    draw_char_in(c, cx, cy, FOREGROUND, BACKGROUND);
    text_line(top + cy)[cx] = (uint8_t)c;
}

/* Draw one kept cell at screen position (cx, cy). */
static void draw_cell(uint16_t cell, uint64_t cx, uint64_t cy) {
    char c = (cell & 0xFF) ? (char)(cell & 0xFF) : ' ';
    if (cell & INVERTED) draw_char_in(c, cx, cy, BACKGROUND, FOREGROUND);
    else draw_char_in(c, cx, cy, FOREGROUND, BACKGROUND);
}

/* Swap the two colours in the cell at (cx, cy). Doing it twice puts the
   cell back exactly, so the cursor never needs to know which character
   is under it. */
static void invert_cell(uint64_t cx, uint64_t cy) {
    if (paused) return;
    for (uint64_t y = cy * CHAR_H; y < (cy + 1) * CHAR_H; y++) {
        uint32_t *line = pixel_row(y);
        for (uint64_t x = cx * CHAR_W; x < (cx + 1) * CHAR_W; x++) {
            line[x] = line[x] == FOREGROUND ? BACKGROUND : FOREGROUND;
        }
    }
}

static void hide_cursor(void) {
    if (cursor_drawn) invert_cell(cursor_x, cursor_y);
    cursor_drawn = false;
}

static void draw_cursor(void) {
    if (cursor_wanted && !cursor_drawn && looking_back == 0) {
        invert_cell(cursor_x, cursor_y);
        cursor_drawn = true;
    }
}

static bool same_cell(uint16_t a, uint16_t b) {
    if ((a & 0xFF) == 0) a |= ' ';
    if ((b & 0xFF) == 0) b |= ' ';
    return a == b;
}

/* Move every line of text up by one and clear the bottom line. The top
   line is not lost: it stays in text[] until SCROLLBACK lines later. The
   pixels are drawn again, only where they change, and not copied: reading the
   screen's memory is very slow on a real graphics card. */
static void scroll(void) {
    for (uint64_t y = 0; y + 1 < rows && !paused; y++) {
        const uint16_t *here = text_line(top + y), *below = text_line(top + y + 1);
        for (uint64_t x = 0; x < columns; x++) {
            if (!same_cell(here[x], below[x])) draw_cell(below[x], x, y);
        }
    }
    fill_rect(0, (rows - 1) * CHAR_H, columns * CHAR_W, CHAR_H, BACKGROUND);
    top++;
    memset(text_line(top + rows - 1), 0, sizeof(text[0]));
}

/* Redraw the whole screen from text[], looking_back lines up. */
static void redraw_screen(void) {
    for (uint64_t y = 0; y < rows; y++) {
        uint16_t *line = text_line(top - looking_back + y);
        for (uint64_t x = 0; x < columns; x++) draw_cell(line[x], x, y);
    }
    if (looking_back) {
        /* Say so on the bottom row, in inverted colours. */
        char note[64] = " Scrolled back ";
        char number[24];
        uint64_t n = looking_back, i = 0;
        do { number[i++] = '0' + n % 10; n /= 10; } while (n);
        size_t at = strlen(note);
        while (i) note[at++] = number[--i];
        const char *rest = " lines: Page Down to return ";
        memcpy(note + at, rest, strlen(rest) + 1);
        size_t note_length = strlen(note);
        for (uint64_t x = 0; x < columns; x++) {     /* the whole row, padded */
            draw_char_in(x < note_length ? note[x] : ' ', x, rows - 1, BACKGROUND, FOREGROUND);
        }
    }
}

/* Any new output goes to the live screen: stop looking back first. */
static void back_to_live(void) {
    if (looking_back == 0) return;
    looking_back = 0;
    redraw_screen();
}

static void new_line(void) {
    cursor_x = 0;
    if (cursor_y + 1 < rows) {
        cursor_y++;
    } else {
        scroll();
    }
}

static void start_page(bool forget) {
    if (!ready) return;
    lock_acquire(&console_lock);
    /* Start a fresh, empty screen below everything. */
    looking_back = 0;
    top += rows;
    if (forget) oldest = top;
    for (uint64_t y = 0; y < rows; y++) memset(text_line(top + y), 0, sizeof(text[0]));
    fill_rect(0, 0, screen.width, screen.height, BACKGROUND);
    cursor_x = cursor_y = 0;
    cursor_drawn = false;
    draw_cursor();
    lock_release(&console_lock);
}

/* Forgets all the lines before it: scrolling back stops at the top of the
   cleared screen, so cleared text never comes back. */
void console_clear(void) {
    start_page(true);
}

void console_new_page(void) {
    start_page(false);
}

void console_scroll_view(int64_t lines) {
    if (!ready) return;
    lock_acquire(&console_lock);
    /* How far back can we go: to the oldest line since the last clear,
       or the oldest line the ring still holds, whichever is later. */
    uint64_t first = oldest;
    if (top + rows > SCROLLBACK && top + rows - SCROLLBACK > first) {
        first = top + rows - SCROLLBACK;
    }
    uint64_t kept = top - first;
    int64_t want = (int64_t)looking_back + lines;
    if (want < 0) want = 0;
    if ((uint64_t)want > kept) want = kept;
    if ((uint64_t)want != looking_back) {
        hide_cursor();
        looking_back = want;
        redraw_screen();
        if (looking_back == 0) draw_cursor();   /* only on the live screen */
    }
    lock_release(&console_lock);
}

uint64_t console_columns(void) {
    return ready ? columns : 80;
}

uint64_t console_rows(void) {
    return ready ? rows : 25;
}

void console_show_cursor(bool show) {
    if (!ready) return;
    lock_acquire(&console_lock);
    cursor_wanted = show;
    if (show && looking_back == 0) draw_cursor();
    else hide_cursor();
    lock_release(&console_lock);
}

void console_draw_at(uint64_t column, uint64_t row, char c, bool inverted) {
    if (!ready || column >= columns || row >= rows) return;
    lock_acquire(&console_lock);
    hide_cursor();
    back_to_live();
    uint16_t cell = (uint8_t)c | (inverted ? INVERTED : 0);
    text_line(top + row)[column] = cell;
    draw_cell(cell, column, row);
    draw_cursor();
    lock_release(&console_lock);
}

void console_move_cursor(uint64_t column, uint64_t row) {
    if (!ready || column >= columns || row >= rows) return;
    lock_acquire(&console_lock);
    hide_cursor();
    back_to_live();
    cursor_x = column;
    cursor_y = row;
    draw_cursor();
    lock_release(&console_lock);
}

void console_pause(bool pause) {
    if (!ready) return;
    lock_acquire(&console_lock);
    paused = pause;
    if (!pause) {
        /* Graphics drew over everything: draw all the text again. */
        cursor_drawn = false;
        redraw_screen();
        draw_cursor();
    }
    lock_release(&console_lock);
}

void console_take_over(void) {
    if (!ready) return;
    gfx_stop();                     /* nobody else draws on it any more */
    console_pause(false);           /* draws all the text */
}

/* ---- A panic's screen ----------------------------------------------------- */

#define PANIC_FOREGROUND 0x00EDF2FA
#define PANIC_BACKGROUND 0x00101827     /* the desktop's Midnight */

static uint64_t panic_x, panic_y, panic_rows;   /* the next character's cell; rows it may use */

void console_panic_start(void) {
    if (!ready) return;
    gfx_stop();
    for (uint64_t y = 0; y < screen.height; y++) {
        uint32_t *line = pixel_row(y);
        for (uint64_t x = 0; x < screen.width; x++) line[x] = PANIC_BACKGROUND;
    }
    panic_x = panic_y = 0;
    panic_rows = rows > PANIC_LAST_ROWS ? rows - PANIC_LAST_ROWS : rows;
}

void console_panic_putc(char c) {
    if (!ready) return;
    if (c == '\n' || panic_x == columns) {
        panic_x = 0;
        panic_y++;
    }
    if (c == '\n' || panic_y >= panic_rows) return;
    const uint8_t *glyph = font_glyph(c);
    for (uint64_t gy = 0; gy < CHAR_H; gy++) {
        uint32_t *p = pixel_row(panic_y * CHAR_H + gy) + panic_x * CHAR_W;
        for (int gx = 0; gx < CHAR_W; gx++) {
            p[gx] = (glyph[gy] << gx) & 0x80 ? PANIC_FOREGROUND : PANIC_BACKGROUND;
        }
    }
    panic_x++;
}

void console_panic_end(void) {
    if (panic_y < panic_rows) return;           /* there is room where it is */
    panic_x = 0;
    panic_y = panic_rows;
    panic_rows = rows;
}

int console_panic_rows_left(void) {
    if (!ready) return -1;
    return panic_y < panic_rows ? (int)(panic_rows - panic_y) : 0;
}

void console_init(struct limine_framebuffer *fb, bool quiet) {
    /* We only know how to draw 32-bit pixels. */
    if (fb->bpp != 32) return;
    screen.address = fb->address;
    screen.width = fb->width;
    screen.height = fb->height;
    screen.pitch = fb->pitch;
    columns = fb->width / CHAR_W;
    rows = fb->height / CHAR_H;
    if (columns > MAX_COLUMNS) columns = MAX_COLUMNS;   /* text[] is this wide */
    paused = quiet;
    ready = true;
    console_clear();
}

static void put(char c) {
    switch (c) {
    case '\n':
        new_line();
        return;
    case '\r':
        cursor_x = 0;
        return;
    case '\b':                       /* move back one character */
        if (cursor_x > 0) cursor_x--;
        return;
    case '\t':
        do put(' '); while (cursor_x % 4 != 0);
        return;
    }
    draw_char(c, cursor_x, cursor_y);
    if (++cursor_x == columns) new_line();
}

void console_putc(char c) {
    if (!ready) return;
    lock_acquire(&console_lock);
    hide_cursor();                   /* never draw over (or scroll) the cursor */
    back_to_live();
    put(c);
    draw_cursor();
    lock_release(&console_lock);
}
