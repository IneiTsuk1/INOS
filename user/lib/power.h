/* Ending the session, and the machine (docs/app-api.md). There is no sleep, and
   nothing is known about batteries: inos has no driver for either. */
#pragma once

enum power { POWER_LOG_OUT, POWER_RESTART, POWER_OFF };

/* On a desktop: every window is asked to close, so that programs can ask what to
   do with work that is not saved, and then it happens. Without one, init does it
   (not POWER_LOG_OUT), for root only. It returns at once: 0, or -1 with errno
   EPERM: that is for the user whose desktop it is, and not for an app that does
   without some permission. */
int power_request(enum power what);
