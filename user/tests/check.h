/* For tests: one line for each thing that is checked, and how many of each. */
#pragma once
#include "libc.h"

static int passed, failed;

static void check(bool ok, const char *what) {
    printf("  %s  %s\n", ok ? "ok    " : "FAILED", what);
    if (ok) passed++;
    else failed++;
}
