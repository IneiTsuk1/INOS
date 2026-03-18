#include "stdint.h"
#include "util.h"
#include "vga.h"

uint16_t column = 0;
uint16_t line = 0;
volatile uint16_t* const vga = (volatile uint16_t* const) 0xC00B8000;
const uint16_t defaultColor = (COLOR8_LIGHT_GREY << 8) | (COLOR8_BLACK << 12);
uint16_t currentColor = defaultColor;

// Basic VGA operations
void udpateCursorPos() {
    uint16_t pos = line * WIDTH + column;
    outPortB(0x3D4, 0x0F);
    outPortB(0x3D5, (uint8_t)(pos & 0xFF));
    outPortB(0x3D4, 0x0E);
    outPortB(0x3D5, (uint8_t)((pos >> 8) & 0xFF));
}

void Reset() {
    line = 0;
    column = 0;
    currentColor = defaultColor;

    for (uint16_t y = 0; y < HEIGHT; y++) {
        for (uint16_t x = 0; x < WIDTH; x++) {
            vga[y * WIDTH + x] = ' ' | currentColor;
        }
    }
    udpateCursorPos();
}

void scrollUp() {
    for (uint16_t y = 1; y < HEIGHT; y++) {
        for (uint16_t x = 0; x < WIDTH; x++) {
            vga[(y-1) * WIDTH + x] = vga[y * WIDTH + x];
        }
    }
    for (uint16_t x = 0; x < WIDTH; x++) {
        vga[(HEIGHT-1) * WIDTH + x] = ' ' | currentColor;
    }
}

void newLine() {
    if (line < HEIGHT - 1) {
        line++;
    } else {
        scrollUp();
    }
    column = 0;
    udpateCursorPos();
}

static void delete_at(uint16_t col, uint16_t ln) {
    for (uint16_t cur_ln = ln; cur_ln < HEIGHT; cur_ln++) {
        // Shift this line left from col
        uint16_t start = (cur_ln == ln) ? col : 0;
        for (uint16_t x = start; x < WIDTH - 1; x++) {
            vga[cur_ln * WIDTH + x] = vga[cur_ln * WIDTH + x + 1];
        }

        // Pull first char from next line to fill the end of this one
        if (cur_ln < HEIGHT - 1) {
            uint16_t first_char = vga[(cur_ln + 1) * WIDTH] & 0xFF;
            vga[cur_ln * WIDTH + WIDTH - 1] = (uint8_t)first_char | currentColor;

            if (first_char == ' ' || first_char == 0) {
                // Nothing to pull, clear the end and stop
                vga[cur_ln * WIDTH + WIDTH - 1] = ' ' | currentColor;
                break;
            }
        } else {
            // Last line, just clear the end
            vga[cur_ln * WIDTH + WIDTH - 1] = ' ' | currentColor;
        }
    }
}

void Backspace() {
    if (column == 0 && line == 0) return; // top-left: nothing to delete
    if (column == 0) {
        line--;
        column = WIDTH - 1;
    } else {
        column--;
    }
    delete_at(column, line);
    udpateCursorPos();
}

// Cursor movement for arrows
void vga_move_cursor_left() {
    if (column > 0) column--;
}
void vga_move_cursor_right() {
    if (column < WIDTH - 1) column++;
}
void vga_move_cursor_up() {
    if (line > 0) line--;
}
void vga_move_cursor_down() {
    if (line < HEIGHT - 1) line++;
}

// Insert a character at a specific position, cascading overflow downward
static void insert_at(uint16_t col, uint16_t ln, char c) {
    char carry = c;
    uint16_t cur_col = col;
    bool_t needs_scroll = false;

    for (uint16_t cur_ln = ln; cur_ln < HEIGHT; cur_ln++) {
        char overflow = vga[cur_ln * WIDTH + WIDTH - 1] & 0xFF;

        for (uint16_t x = WIDTH - 1; x > cur_col; x--) {
            vga[cur_ln * WIDTH + x] = vga[cur_ln * WIDTH + x - 1];
        }

        vga[cur_ln * WIDTH + cur_col] = (uint8_t)carry | currentColor;

        cur_col = 0;

        if (overflow == ' ' || overflow == 0) return; // nothing pushed off, done
        carry = overflow;

        if (cur_ln == HEIGHT - 1) {
            needs_scroll = true;
            break;
        }
    }

    if (needs_scroll) {
        scrollUp();
        if (line > 0) line--;

        // Place the final carry onto the last line
        for (uint16_t x = WIDTH - 1; x > 0; x--) {
            vga[(HEIGHT - 1) * WIDTH + x] = vga[(HEIGHT - 1) * WIDTH + x - 1];
        }
        vga[(HEIGHT - 1) * WIDTH] = (uint8_t)carry | currentColor;
    }
}

void vga_insert_char(char c) {
    insert_at(column, line, c);
    column++;
    if (column >= WIDTH) {
        column = 0;
        if (line < HEIGHT - 1) {
            line++;
        }
    }
    udpateCursorPos();
}

// Print string to screen
void print(const char* s) {
    while (*s) {
        switch (*s) {
            case '\n': newLine(); break;
            case '\r': column = 0; break;
            case '\b': Backspace(); break;
            case '\t': {
                uint8_t tab = 4 - (column % 4);
                for (uint8_t i = 0; i < tab; i++) {
                    if (column == WIDTH) newLine();
                    vga[line * WIDTH + column++] = ' ' | currentColor;
                }
                break;
            }
            default:
                if (column == WIDTH) newLine();
                vga[line * WIDTH + column++] = *s | currentColor;
                break;
        }
        s++;
    }
    udpateCursorPos();
}