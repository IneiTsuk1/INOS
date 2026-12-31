/* head [-n N] [FILE...]: the first N lines (10 if not given). */
#include "libc.h"

static void head(FILE *in, long lines) {
    int c;
    while (lines > 0 && (c = getc(in)) != EOF) {
        putchar(c);
        if (c == '\n') lines--;
    }
}

int main(int argc, char **argv) {
    long lines = 10;
    int c;
    while ((c = getopt(argc, argv, "n:")) != -1) {
        if (c == 'n') lines = atol(optarg);
        else return 2;
    }
    setvbuf(stdout, NULL, _IOFBF, 0);
    if (optind == argc) {
        head(stdin, lines);
        return 0;
    }
    int result = 0;
    for (int i = optind; i < argc; i++) {
        FILE *f = fopen(argv[i], "r");
        if (f == NULL) {
            fflush(stdout);
            fprintf(stderr, "head: %s: %s\n", argv[i], strerror(errno));
            result = 1;
            continue;
        }
        if (argc - optind > 1) printf("%s==> %s <==\n", i > optind ? "\n" : "", argv[i]);
        head(f, lines);
        fclose(f);
    }
    return result;
}
