/* For moduletest: signed, but built for another kernel. */
#include "module.h"

static int init(void) { return 0; }
static void leave(void) { }

MODULE_FOR("inos-0000000000000000", "badabi", "Must not load", init, leave);
