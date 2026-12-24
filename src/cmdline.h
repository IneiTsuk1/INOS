#pragma once
#include <stdbool.h>

/* The kernel's command line, from limine.conf. With nothing on it, inos
   boots to the desktop. "recovery" (or "text", its older name) boots to the
   shell on the whole screen, showing the kernel's messages, with no desktop.
   "selftest" runs the tests in /tests/selftest.sh instead of the shell
   (make test). */

/* The whole line; "" if there is none. */
const char *cmdline_text(void);

/* Is `word` one of the space-separated words on it? */
bool cmdline_has(const char *word);
