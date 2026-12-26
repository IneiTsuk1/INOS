/* For moduletest: signed, but it cannot start: /dev/null is taken. */
#include "module.h"
#include "devfs.h"

static const struct devfs_device device = { .name = "null" };

static int init(void) { return devfs_add(&device); }
static void leave(void) { devfs_remove(&device); }

MODULE("failinit", "Must not load", init, leave);
