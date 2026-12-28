#pragma once
#include <stdbool.h>

/* The panic command (tests/panictest.py uses it): break the kernel in one of
   several ways, to see that its last report can be relied on. */

/* The ways, for the command's help. */
extern const char panic_test_kinds[];

/* Returns only if there is no way called `kind` (false), or it did not work. */
bool panic_test(const char *kind);
