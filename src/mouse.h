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
    int8_t wheel;                   /* steps turned since the last event: positive is down */
};

/* Find the PS/2 mouse, switch it on, and keep its position inside a
   screen of width x height pixels, starting in the middle. Returns false
   if no mouse answered. */
bool mouse_init(int width, int height);

/* The screen has another size from now on. The pointer stays where it is, if that
   is still on it. */
void mouse_set_screen(int width, int height);

/* Did one answer then? */
bool mouse_present(void);

/* Print that, and what it and we said to each other (for the report). */
void mouse_show(void);

/* True if QEMU's absolute pointer (the vmmouse) is in use: the pointer
   follows the host's pointer without QEMU having to capture it. */
bool mouse_absolute(void);

/* A movement from another mouse (a USB one): dx and dy in pixels, down
   and right positive, the wheel (down positive), and the buttons held
   (MOUSE_ bits). */
void mouse_move(int dx, int dy, int wheel, uint8_t buttons);

/* Where the pointer is now (step 55). */
void mouse_where(int *x_out, int *y_out);

/* A function that gets every movement and button change instead of
   mouse_poll, in the interrupt handler: it must not sleep. NULL: no sink.
   It returns false to leave the event for mouse_poll. */
typedef bool (*mouse_sink_fn)(const struct mouse_event *e);
void mouse_set_sink(mouse_sink_fn sink);

/* Take the next movement or button change, if any. */
bool mouse_poll(struct mouse_event *e);
