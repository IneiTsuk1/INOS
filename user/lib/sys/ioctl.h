#pragma once
#include "inos/abi.h"           /* TIOCGWINSZ ..., struct winsize */

/* A terminal's requests: TIOCGWINSZ and TIOCSWINSZ (a struct winsize *),
   and TIOCSCTTY (0), which makes a pseudo-terminal's Ctrl+C go to the
   caller's process group; only a session leader may (setsid). */
int ioctl(int fd, unsigned long request, ...);
