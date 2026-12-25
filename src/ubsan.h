#pragma once

/* A kernel built with `make UBSAN=1` checks for undefined behaviour while
   it runs: clang puts a check at every operation that could have it
   (overflow, bad shifts, misaligned or NULL pointers, indexes outside an
   array), which calls ubsan.c. Each place is reported once, on the serial
   port, and the kernel goes on. */

/* Print every report so far; how many there were. 0 in an ordinary kernel. */
int ubsan_list(void);
