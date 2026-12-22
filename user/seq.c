/* seq [FIRST [STEP]] LAST: count from FIRST (1) to LAST by STEP (1).
   Whole numbers print as such; with a fraction anywhere, as %g. */
#include "libc.h"

int main(int argc, char **argv) {
    if (argc < 2 || argc > 4) {
        fprintf(stderr, "Usage: seq [FIRST [STEP]] LAST\n");
        return 2;
    }
    double first = 1, step = 1, last = strtod(argv[argc - 1], NULL);
    if (argc >= 3) first = strtod(argv[1], NULL);
    if (argc == 4) step = strtod(argv[2], NULL);
    if (step == 0) {
        fprintf(stderr, "seq: the step cannot be 0\n");
        return 2;
    }
    bool whole = floor(first) == first && floor(step) == step;
    setvbuf(stdout, NULL, _IOFBF, 0);
    for (long i = 0;; i++) {
        double v = first + (double)i * step;        /* no error builds up */
        if (step > 0 ? v > last : v < last) break;
        if (whole) printf("%.0f\n", v);
        else printf("%g\n", v);
        if (ferror(stdout)) return 1;           /* the reader has gone */
    }
    return 0;
}
