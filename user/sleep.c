/* sleep SECONDS: wait. Fractions are fine: sleep 0.25. */
#include "libc.h"

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: sleep SECONDS\n");
        return 2;
    }
    char *end;
    double seconds = strtod(argv[1], &end);
    if (end == argv[1] || *end || seconds < 0) {
        fprintf(stderr, "sleep: %s is not a number of seconds\n", argv[1]);
        return 2;
    }
    struct timespec t = { (time_t)seconds, (long)((seconds - floor(seconds)) * 1e9) };
    while (nanosleep(&t, &t) < 0 && errno == EINTR) { }
    return 0;
}
