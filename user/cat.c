/* cat [-n] [FILE...]: print files one after another, or standard input
   with no files (or for "-"). -n numbers the lines. */
#include "libc.h"

static bool number;
static long line_number = 1;
static bool at_line_start = true;

static int copy_out(FILE *in, const char *name) {
    char buffer[4096];
    ssize_t n;
    bool typed = isatty(fileno(in));            /* show each line at once, not after 4096 bytes */
    while ((n = read(fileno(in), buffer, sizeof(buffer))) > 0 || (n < 0 && errno == EINTR)) {
        if (n < 0) continue;
        if (!number) fwrite(buffer, 1, (size_t)n, stdout);
        for (ssize_t i = 0; number && i < n; i++) {
            if (at_line_start) printf("%6ld\t", line_number++);
            putchar(buffer[i]);
            at_line_start = buffer[i] == '\n';
        }
        if (typed) fflush(stdout);
    }
    if (n < 0) {
        fprintf(stderr, "cat: %s: %s\n", name, strerror(errno));
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "n")) != -1) {
        if (c == 'n') number = true;
        else return 2;
    }
    setvbuf(stdout, NULL, _IOFBF, 0);           /* exit writes out the rest */
    if (optind == argc) return copy_out(stdin, "standard input");
    int result = 0;
    for (int i = optind; i < argc; i++) {
        if (strcmp(argv[i], "-") == 0) {
            result |= copy_out(stdin, "standard input");
            continue;
        }
        FILE *f = fopen(argv[i], "r");
        if (f == NULL) {
            fflush(stdout);
            fprintf(stderr, "cat: %s: %s\n", argv[i], strerror(errno));
            result = 1;
            continue;
        }
        result |= copy_out(f, argv[i]);
        fclose(f);
    }
    return result;
}
