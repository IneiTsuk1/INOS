#pragma once
#include <stdbool.h>
#include <stddef.h>

/* The kernel's command line, from limine.conf. With nothing on it, inos
   boots to the desktop. "recovery" (or "text", its older name) boots to the
   shell on the whole screen, showing the kernel's messages, with no desktop.
   "root=vda1" starts from that disk, though it is not marked as inos's
   (storage.h). "selftest" runs the tests in /tests/selftest.sh instead of the shell
   (make test). */

/* The whole line; "" if there is none. */
const char *cmdline_text(void);

/* Is `word` one of the space-separated words on it? */
bool cmdline_has(const char *word);

/* What `name=VALUE` on it says, in `out`; "" if it is not there, or too long. */
void cmdline_value(const char *name, char *out, size_t size);
