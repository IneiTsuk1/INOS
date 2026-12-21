#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Mouse buttons, as bits of mouse_event.buttons. */
#define MOUSE_LEFT   1
#define MOUSE_RIGHT  2
#define MOUSE_MIDDLE 4

/* Where the mouse is after one movement, and which buttons are down. */
struct mouse_event {
    int x, y;                       /* on the screen: 0,0 is the top left */
    uint8_t buttons;
};

/* Find the PS/2 mouse, switch it on, and keep its position inside a
   screen of width x height pixels, starting in the middle. Returns false
   if no mouse answered. */
bool mouse_init(int width, int height);

/* True if QEMU's absolute pointer (the vmmouse) is in use: the pointer
   follows the host's pointer without QEMU having to capture it. */
bool mouse_absolute(void);

/* A movement from another mouse (a USB one): dx and dy in pixels, down
   and right positive, and the buttons held (MOUSE_ bits). */
void mouse_move(int dx, int dy, uint8_t buttons);

/* Where the pointer is now (step 55). */
void mouse_where(int *x_out, int *y_out);

/* Take the next movement or button change, if any. */
bool mouse_poll(struct mouse_event *e);
