/* For tests/panictest.py: signed, but its init has a bug that ends the kernel. */
#include "module.h"

static int init(void) {
    *(volatile int *)0xFFFFD80000000000ull = 1;     /* nothing is there */
    return 0;
}
static void leave(void) { }

MODULE("faulty", "Panics", init, leave);
