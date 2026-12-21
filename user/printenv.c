/* printenv [NAME]: print an exported variable, or all of them. */
#include "libc.h"

int main(int argc, char **argv) {
    if (argc > 1) {
        const char *value = getenv(argv[1]);
        if (value == NULL) return 1;    /* no such variable: print nothing */
        printf("%s\n", value);
        return 0;
    }
    for (char **e = environ; *e; e++) printf("%s\n", *e);
    return 0;
}
