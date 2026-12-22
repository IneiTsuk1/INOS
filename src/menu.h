#pragma once
#include <stdbool.h>

/* What the desktop's start menu offers: the programs listed in
   /etc/desktop.menu, and the desktop's own entries after them. This part
   knows what the entries are and how to start a program; wm.c draws the
   menu and carries out the desktop's own actions. */

#define MENU_FILE "/etc/desktop.menu"
#define MENU_MAX_ITEMS 16

enum menu_action {
    MENU_PROGRAM,                   /* start `path` with `args`            */
    MENU_TERMINAL,                  /* bring the terminal to the front     */
    MENU_CLOCK,                     /* the same for the clock, or open it  */
    MENU_TEXT_CONSOLE,              /* leave the desktop                   */
    MENU_RESTART,
    MENU_SHUT_DOWN,
};

struct menu_item {
    enum menu_action action;
    bool new_group;                 /* a line is drawn above it */
    char label[24];
    char path[64], args[64];        /* MENU_PROGRAM only */
};

/* Fill `items` (room for MENU_MAX_ITEMS). Returns how many there are.
   Programs that are not on the disk are left out. */
int menu_load(struct menu_item *items);

/* Start a MENU_PROGRAM entry's program, as the shell's `start` does. Reads
   the disk, so not for the compositor's thread. Prints why if it fails. */
bool menu_start_program(const struct menu_item *item);
