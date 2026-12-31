/* rmdir DIRECTORY...: remove empty directories. */
#include "libc.h"

int main(int argc, char **argv) {
    int result = 0;
    for (int i = 1; i < argc; i++) {
        if (rmdir(argv[i]) < 0) {
            fprintf(stderr, "rmdir: %s: %s\n", argv[i], strerror(errno));
            result = 1;
        }
    }
    return result;
}
