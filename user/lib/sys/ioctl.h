#pragma once
#include "inos/abi.h"           /* TIOCGWINSZ ..., struct winsize */

/* A terminal's requests: TIOCGWINSZ and TIOCSWINSZ (a struct winsize *),
   and TIOCSCTTY (0), which makes a pseudo-terminal the one of the caller's
   session, with the caller's process group in the foreground; only a session
   leader may (setsid). TIOCGPGRP and TIOCSPGRP are tcgetpgrp and tcsetpgrp. */
int ioctl(int fd, unsigned long request, ...);
