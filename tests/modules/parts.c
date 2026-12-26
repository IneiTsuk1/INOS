/* For moduletest: data, .bss, constants, tables of pointers and calls through
   them all have to work. init returns another error for each that does not. */
#include "module.h"
#include "string.h"
#include "inos/errno.h"

static int data = 41;
static uint8_t zeros[3 * 4096];
static const char *const words[] = { "one", "two", "three" };
static int (*volatile call)(int);

static int add_one(int x) { return x + 1; }

static int init(void) {
    data++;
    if (data != 42) return -EIO;
    for (unsigned i = 0; i < sizeof(zeros); i++) {
        if (zeros[i] != 0) return -ERANGE;
        zeros[i] = (uint8_t)i;
    }
    if (strcmp(words[2], "three") != 0) return -EFAULT;
    call = add_one;
    return call(data) == 43 ? 0 : -ENOSYS;
}

/* No exit: it stays. */
MODULE("parts", "Every kind of section", init, NULL);
