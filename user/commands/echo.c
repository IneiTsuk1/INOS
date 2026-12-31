/* echo [-n] [WORD...]: print the words with spaces between them, and a
   newline unless -n. */
#include "libc.h"

int main(int argc, char **argv) {
    int i = 1;
    bool newline = true;
    if (argc > 1 && strcmp(argv[1], "-n") == 0) newline = false, i++;
    setvbuf(stdout, NULL, _IOFBF, 0);
    for (int first = i; i < argc; i++) {
        if (i > first) putchar(' ');
        fputs(argv[i], stdout);
    }
    if (newline) putchar('\n');
    return 0;
}
