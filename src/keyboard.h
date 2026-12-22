#pragma once
#include <stdbool.h>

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
#define KEY_MENU      0x89          /* the Windows key: the desktop's start menu. Only
                                       the desktop gets it, never keyboard_getchar */

/* Ctrl + a letter gives the letter's control code, as on a real terminal:
   Ctrl+A is 1, Ctrl+C is 3, and so on. */
#define CTRL(letter) ((letter) & 0x1F)

/* Start handling key presses from the PS/2 keyboard (IRQ 1). */
void keyboard_init(void);

/* A key from another source (the serial port, a USB keyboard), as a
   character or one of the KEY_ codes: it goes where PS/2 keys go (the
   desktop, or the buffer keyboard_getchar reads). Safe in interrupts. */
void keyboard_type(int key);

/* The same, but always for the shell, even while a desktop window has
   the keys: the serial console is the shell's own (item 51). */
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

/* Step 55: a function that sees every key first, in the interrupt
   handler. If it returns true it has taken the key, and nobody waiting in
   keyboard_getchar gets it (nor does Ctrl+C count). NULL: no sink. */
typedef bool (*keyboard_sink)(int key);
void keyboard_set_sink(keyboard_sink sink);

