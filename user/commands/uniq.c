/* uniq [-c] [-d] [FILE]: drop lines that repeat the one before. -c puts
   how many there were in front; -d shows only the repeated ones. */
#include "libc.h"

int main(int argc, char **argv) {
    bool counts = false, only_repeated = false;
    int c;
    while ((c = getopt(argc, argv, "cd")) != -1) {
        if (c == 'c') counts = true;
        else if (c == 'd') only_repeated = true;
        else return 2;
    }
    FILE *in = stdin;
    if (optind < argc && (in = fopen(argv[optind], "r")) == NULL) {
        fprintf(stderr, "uniq: %s: %s\n", argv[optind], strerror(errno));
        return 1;
    }
    setvbuf(stdout, NULL, _IOFBF, 0);
    char *previous = NULL, *line = NULL;
    size_t size = 0;
    long repeats = 0;
    for (;;) {
        ssize_t n = getline(&line, &size, in);
        if (n > 0 && line[n - 1] == '\n') line[n - 1] = '\0';
        if (previous && (n < 0 || strcmp(line, previous) != 0)) {
            if (!only_repeated || repeats > 1) {
                if (counts) printf("%7ld ", repeats);
                puts(previous);
            }
            free(previous);
            previous = NULL;
        }
        if (n < 0) break;
        if (previous == NULL) {
            previous = strdup(line);
            repeats = 0;
        }
        repeats++;
    }
    free(line);
    return 0;
}
