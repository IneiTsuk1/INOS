/* The terminal's settings. In a terminal window all of these work: turn
   ICANON off to read single keys. The text console always edits a line at a
   time, and there a program can only turn ECHO off (for a password): read
   the settings back to see which took. */
#pragma once
#include "inos/abi.h"           /* struct termios, ECHO, ICANON ... */

typedef uint32_t tcflag_t;
typedef uint8_t cc_t;

#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2

int tcgetattr(int fd, struct termios *out);
int tcsetattr(int fd, int when, const struct termios *settings);
