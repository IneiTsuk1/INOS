/* Doing what only root may, from a window: root's password is asked for in a
   dialog, and /bin/su checks it and runs the command. The app itself stays
   the user's. It needs the permission `all` (docs/apps.md): a program that
   gave up any right gets none from su. */
#pragma once
#include "ui.h"

/* Run `command` (one line for /bin/sh, so with nothing in it that somebody
   else could have written) as root, and wait for it. `why` is what the
   dialog says it is for. When it fails, `said` gets what the command
   printed. ADMIN_CANCELLED: the user did not want to. */
enum admin_result { ADMIN_DONE, ADMIN_FAILED, ADMIN_CANCELLED };
enum admin_result admin_run(struct ui *owner, const char *why, const char *command, char *said, size_t size);
/* The same, and the command reads `input`: for what must not be on its line, where
   everybody can see it, such as a password. */
enum admin_result admin_run_with(struct ui *owner, const char *why, const char *command, const char *input,
                                 char *said, size_t size);

/* Run a program as we are, give it `input` (or NULL), and wait. What it said goes in
   `said`. Its exit code, or -1. */
int admin_program(char *const argv[], const char *input, char *said, size_t size);
