#pragma once
#include <stdbool.h>

/* Everything that inos knows about the PC it runs on, as text: its devices, what
   drivers made of them, and the messages since the start. For finding out why
   something does not work on a PC that nobody else has. With "report" on the
   kernel's command line it is saved at every start. */

/* Where: on the disk that other systems can read too. */
#define REPORT_FILE "/fat/inos-report.txt"

void report_print(void);

/* Into a file, instead of what it held. False (it says so) if that did not work. */
bool report_save(const char *path);
