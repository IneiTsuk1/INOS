#pragma once
#include <stdbool.h>

/* The first program, /bin/init (user/init.c, docs/session.md): it starts and
   watches everything else that runs in the background, the desktop's
   session manager too. The kernel only starts it, and asks it to close
   everything before the machine goes off. */

/* Start it. With `desktop`, it starts the services marked "desktop" too.
   False if it is not on the disk, or there is no memory. */
bool init_start(bool desktop);

bool init_running(void);

/* Ask it to end every service and then restart the machine, or switch it
   off, and wait for that. Returns only if there is no init, or it took too
   long: do it without it then. */
void init_power(bool restart);

/* Is there a desktop, or a login screen? And wait for one, at most `ms`. */
bool init_desktop_running(void);
bool init_wait_desktop(int ms);
