/* The terminal's settings. inos's terminal edits a line at a time and
   always will; what a program can change is whether typed text is shown
   (ECHO): off while a password is typed. */
#pragma once
#include "inos/abi.h"           /* struct termios, ECHO, ICANON ... */

typedef uint32_t tcflag_t;
typedef uint8_t cc_t;

#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2

int tcgetattr(int fd, struct termios *out);
int tcsetattr(int fd, int when, const struct termios *settings);
