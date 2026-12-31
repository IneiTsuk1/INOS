#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Which layout the keys are printed with: 0 for a US keyboard, 1 for a
   UK keyboard. UK keyboards have an extra key next to left Shift (\ and |)
   and move " @ # ~ to other keys. Change it and run make again. */
#define KEYBOARD_UK 0

/* Keys that have no character get codes above 127. */
#define KEY_UP     0x80
#define KEY_DOWN   0x81
#define KEY_LEFT   0x82
#define KEY_RIGHT  0x83
#define KEY_HOME   0x84
#define KEY_END    0x85
#define KEY_DELETE 0x86
#define KEY_PAGE_UP   0x87
#define KEY_PAGE_DOWN 0x88
#define KEY_MENU      0x89          /* the Windows key: the desktop's launcher. Only
                                       the desktop gets it, never keyboard_getchar */
#define KEY_F2        0x8A          /* and so it is with these two: rename, */
#define KEY_F5        0x8B          /* and look again */

/* Ctrl + a letter gives the letter's control code, as on a real terminal:
   Ctrl+A is 1, Ctrl+C is 3, and so on. */
#define CTRL(letter) ((letter) & 0x1F)

/* Start handling key presses from the PS/2 keyboard (IRQ 1). */
void keyboard_init(void);

/* Has this machine a controller for a PS/2 keyboard? Whether one is plugged in
   cannot be told. */
bool keyboard_present(void);

/* What a keyboard driver (PS/2 here, USB in usb_hid.c) reports: every key
   that goes down, up, or repeats while held. `code` is the key's USB HID
   usage number, whatever keyboard it is on; `state` and `modifiers` are the
   INPUT_ values in inos/abi.h; `key` is what it types: a character, a KEY_
   code, or 0. Safe in interrupts. */
struct key_event {
    uint8_t code;
    uint8_t state;
    uint8_t modifiers;
    int key;
};
void keyboard_event(const struct key_event *e);

/* A function that gets every key event, in the interrupt handler: a program
   has the keyboard (display.c). Then nothing goes to keyboard_getchar. NULL: none. */
typedef void (*keyboard_event_sink)(const struct key_event *e);
void keyboard_set_event_sink(keyboard_event_sink sink);

/* INPUT_ bits for the modifier byte of a USB keyboard's report: one bit for
   each usage from 0xE0 (left Ctrl) to 0xE7 (right Windows). */
uint8_t keyboard_modifiers(uint8_t usb_bits, bool caps_lock);

/* A key typed on the serial port: always for the shell, even while a
   program has the keyboard (item 51). */
void keyboard_type_shell(int key);

/* Wait for the next key and return it: a character, a control code,
   or one of the KEY_ codes above. */
int keyboard_getchar(void);

/* Like keyboard_getchar, but returns -1 at once if no key is waiting. */
int keyboard_poll(void);

/* A key is waiting (keyboard_poll would return one). For poll. */
bool keyboard_has_key(void);

/* Was Ctrl+C pressed since the last call? Clears it. The shell checks
   this while a program runs, without taking keys the program may read. */
bool keyboard_interrupted(void);


