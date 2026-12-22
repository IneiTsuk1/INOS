/* cat [-n] [FILE...]: print files one after another, or standard input
   with no files (or for "-"). -n numbers the lines. */
#include "libc.h"

static bool number;
static long line_number = 1;
static bool at_line_start = true;

static int copy_out(FILE *in, const char *name) {
    char buffer[4096];
    size_t n;
    while ((n = fread(buffer, 1, sizeof(buffer), in)) > 0) {
        if (!number) {
            fwrite(buffer, 1, n, stdout);
            continue;
        }
        for (size_t i = 0; i < n; i++) {
            if (at_line_start) printf("%6ld\t", line_number++);
            putchar(buffer[i]);
            at_line_start = buffer[i] == '\n';
        }
    }
    if (ferror(in)) {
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
