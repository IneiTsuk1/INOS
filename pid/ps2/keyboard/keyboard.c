#include "stdint.h"
#include "stdio.h"
#include "idt.h"
#include "vga.h"
#include "util.h"
#include "keyboard_scancodes.h"

#define KEYBOARD_DATA_PORT 0x60

//set the layout
typedef enum { LAYOUT_US, LAYOUT_UK } KeyboardLayout;
KeyboardLayout active_layout = LAYOUT_UK;

extern void keyboard_callback(struct InterruptRegisters* regs);

bool_t extended = false;
bool_t isShifted = false;
bool_t isCapsLocked = false;

bool_t cursor_moved = false;

void update_leds() {
    uint8_t led = 0;
    if (isCapsLocked) led |= 0x04;  //Caps Lock Led

    outPortB(0x60, 0xED);   //command to set LEDs
    outPortB(0x60, led);    //send LED state
}

char get_char_from_scancode(uint8_t scancode, bool_t extended) {
    char c = 0; // always initialize

    bool_t is_letter = 
        (scancode >= 16 && scancode <= 25) ||   // q-w-e-r-t-y-u-i-o-p
        (scancode >= 30 && scancode <= 38) ||   // a-s-d-f-g-h-j-k-l
        (scancode >= 44 && scancode <= 50);     // z-x-c-v-b-n-m

    if (!extended) {
        if (active_layout == LAYOUT_UK) {
            if (is_letter) {
                // Uppercase if (Caps XOR Shift)
                c = (isCapsLocked ^ isShifted) ? scancode_uk_shift[scancode] : scancode_uk[scancode];
            } else {
                // Symbols & numbers
                c = isShifted ? scancode_uk_shift[scancode] : scancode_uk[scancode];
            }
        } else { // US layout
            if (is_letter) {
                c = (isCapsLocked ^ isShifted) ? scancode_us_shift[scancode] : scancode_us[scancode];
            } else {
                c = isShifted ? scancode_us_shift[scancode] : scancode_us[scancode];
            }
        }
    } else {
        // Extended keys return codes
        switch(scancode) {
            case KEY_UP:    c = 0x01; break;
            case KEY_DOWN:  c = 0x02; break;
            case KEY_LEFT:  c = 0x03; break;
            case KEY_RIGHT: c = 0x04; break;
            case KEY_HOME:  c = 0x05; break;
            case KEY_END:   c = 0x06; break;
            case KEY_INSERT:c = 0x07; break;
            case KEY_DELETE:c = 0x0B; break;
            case KEY_PAGEUP: c = 0x09; break;
            case KEY_PAGEDOWN: c = 0x0A; break;
            default: c = 0; break;
        }
    }

    return c;
}

void keyboard_callback(struct InterruptRegisters* regs){
    (void) regs;
    uint8_t scancode = inPortB(KEYBOARD_DATA_PORT);

    // Extended prefix
    if (scancode == 0xE0) { extended = true; return; }

    // Ignore key releases
    if (scancode & 0x80) {
        uint8_t released = scancode & 0x7F;
        if (released == 0x2A || released == 0x36) isShifted = false;
        extended = false;
        return; 
    }

    // Shift
    if (scancode == 0x2A || scancode == 0x36) { isShifted = true; extended = false; return; }

    // Caps Lock
    if (scancode == 0x3A) { 
        isCapsLocked = !isCapsLocked;
        update_leds();
        extended = false;
        return;
    }

    char c = get_char_from_scancode(scancode, extended);
    extended = false;

    if (c)
    {
        switch(c)
        {
            case '\b': // Backspace
                Backspace();
                cursor_moved = true;
                break;
            case '\n': // Enter
                newLine();
                cursor_moved = false;
                break;
            case 0x03:
                vga_move_cursor_left();
                udpateCursorPos();
                cursor_moved = true;
                break;
            case 0x04: 
                vga_move_cursor_right();
                udpateCursorPos(); 
                cursor_moved = true; 
                break;
            // Add more extended key handling here if needed
            default: {
                if (cursor_moved) {
                    vga_insert_char(c);
                } else {
                    char str[2] = {c, '\0'};
                    print(str); 
                }
                break;
            }
        }
    }
}

void init_keyboard(){
    extended = false;
    isShifted = false;
    isCapsLocked = false;

    irq_install_handler(1, keyboard_callback);
}