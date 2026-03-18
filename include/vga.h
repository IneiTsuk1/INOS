#pragma once


#define COLOR8_BLACK 0
#define COLOR8_BLUE 1
#define COLOR8_GREEN 2
#define COLOR8_CYAN 3
#define COLOR8_RED 4
#define COLOR8_MAGENTA 5
#define COLOR8_BROWN 6
#define COLOR8_LIGHT_GREY 7
#define COLOR8_DARK_GREY 8
#define COLOR8_LIGHT_BLUE 9
#define COLOR8_LIGHT_GREEN 10
#define COLOR8_LIGHT_CYAN 11
#define COLOR8_LIGHT_RED 12
#define COLOR8_LIGHT_MAGENTA 13
#define COLOR8_LIGHT_BROWN 14
#define COLOR8_WHITE 15

#define WIDTH 80
#define HEIGHT 25

void print(const char* s);
void udpateCursorPos();
void scrollUp();
void newLine();
void Reset();

void Backspace();
void vga_move_cursor_left();
void vga_move_cursor_right();
void vga_move_cursor_up();
void vga_move_cursor_down();
void vga_insert_char(char c);
