/* tail [-n N] [FILE...]: the last N lines (10 if not given). It keeps
   the last N lines it read in a ring, so it works on pipes too. */
#include "libc.h"

static int tail(FILE *in, long count) {
    if (count <= 0) return 0;
    char **ring = calloc((size_t)count, sizeof(char *));
    size_t *sizes = calloc((size_t)count, sizeof(size_t));
    if (ring == NULL || sizes == NULL) {
        fprintf(stderr, "tail: out of memory\n");
        free(ring);
        free(sizes);
        return 1;
    }
    long seen = 0;
    while (getline(&ring[seen % count], &sizes[seen % count], in) >= 0) seen++;
    long first = seen > count ? seen - count : 0;
    for (long i = first; i < seen; i++) fputs(ring[i % count], stdout);
    for (long i = 0; i < count; i++) free(ring[i]);
    free(ring);
    free(sizes);
    return 0;
}

int main(int argc, char **argv) {
    long lines = 10;
    int c;
    while ((c = getopt(argc, argv, "n:")) != -1) {
        if (c == 'n') lines = atol(optarg);
        else return 2;
    }
    setvbuf(stdout, NULL, _IOFBF, 0);
    if (optind == argc) return tail(stdin, lines);
    int result = 0;
    for (int i = optind; i < argc; i++) {
        FILE *f = fopen(argv[i], "r");
        if (f == NULL) {
            fflush(stdout);
            fprintf(stderr, "tail: %s: %s\n", argv[i], strerror(errno));
            result = 1;
            continue;
        }
        if (argc - optind > 1) printf("%s==> %s <==\n", i > optind ? "\n" : "", argv[i]);
        result |= tail(f, lines);
        fclose(f);
    }
    return result;
}
