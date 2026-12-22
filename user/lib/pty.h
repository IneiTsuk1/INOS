#pragma once
#include "termios.h"
#include "sys/ioctl.h"

/* A new pseudo-terminal: what is written to one end is read from the
   other, through a terminal's line editing. The settings and size are
   optional (NULL). A pseudo-terminal has no name here: `name` becomes "". */
int openpty(int *master, int *slave, char *name, const struct termios *settings,
            const struct winsize *size);
