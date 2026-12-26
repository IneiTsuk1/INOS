/* For moduletest: signed, but it calls what the kernel does not offer. */
#include "module.h"
#include "pmm.h"

static int init(void) { return pmm_free_frames() != 0; }
static void leave(void) { }

MODULE("nosymbol", "Must not load", init, leave);
