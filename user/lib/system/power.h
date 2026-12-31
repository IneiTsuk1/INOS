/* Ending the session, and the machine, or letting it sleep (docs/app-api.md).
   Nothing is known about batteries: inos has no driver for them. */
#pragma once

enum power { POWER_LOG_OUT, POWER_RESTART, POWER_OFF, POWER_SLEEP };

/* On a desktop: every window is asked to close, so that programs can ask what to
   do with work that is not saved, and then it happens. POWER_SLEEP closes nothing:
   programs stand still, and go on when somebody wakes the machine with a key, a
   mouse button or the power button. Without a desktop, init does it
   (not POWER_LOG_OUT), for root only. It returns at once: 0, or -1 with errno
   EPERM: that is for the user whose desktop it is, and not for an app that does
   without some permission. */
int power_request(enum power what);
