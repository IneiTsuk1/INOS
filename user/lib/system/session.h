/* How the desktop (user/desktop/desktop) and the login screen (user/desktop/greeter.c) end:
   their exit codes tell the session manager (user/services/session.c) what the user
   chose. Anything else is a failure or a crash. */
#pragma once

#define SESSION_DONE         0      /* the desktop: log out. The login screen: someone may
                                       log in, and their name is on its standard output  */
#define SESSION_RESTART      10     /* the machine */
#define SESSION_SHUT_DOWN    11
#define SESSION_TEXT_CONSOLE 12     /* from root's desktop only */

/* Not an end, so never an exit code: the machine sleeps, and the desktop goes on
   afterwards. The desktop writes a byte to this descriptor, a pipe of the session
   manager's. */
#define SESSION_SLEEP        13
#define SESSION_SLEEP_FD     5
