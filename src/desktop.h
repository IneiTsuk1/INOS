#pragma once
#include <stdbool.h>

/* The desktop is a program, /bin/desktop: the display server that manages
   the windows (docs/gui.md). The kernel only starts and stops it. */

/* Start it, and wait until programs can open windows. The text console
   is back whenever it ends. With `terminal`, it opens a terminal window at
   once. False if it runs already, is not on the disk, or could not take the
   screen. */
bool desktop_start(bool terminal);

/* Ask it to close its windows and end, and wait for that. */
void desktop_stop(void);

bool desktop_running(void);
