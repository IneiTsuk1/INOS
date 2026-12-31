/* tee [-a] [FILE...]: copy standard input to standard output and to each
   file (-a adds to their ends). */
#include "libc.h"

#define MAX_FILES 16

int main(int argc, char **argv) {
    bool append = false;
    int c;
    while ((c = getopt(argc, argv, "a")) != -1) {
        if (c == 'a') append = true;
        else return 2;
    }
    int files[MAX_FILES], count = 0, result = 0;
    for (int i = optind; i < argc && count < MAX_FILES; i++) {
        int fd = open(argv[i], O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC), 0644);
        if (fd < 0) {
            fprintf(stderr, "tee: %s: %s\n", argv[i], strerror(errno));
            result = 1;
        } else {
            files[count++] = fd;
        }
    }
    char buffer[4096];
    ssize_t n;
    while ((n = read(STDIN_FILENO, buffer, sizeof(buffer))) > 0) {
        write(STDOUT_FILENO, buffer, (size_t)n);
        for (int i = 0; i < count; i++) {
            if (write(files[i], buffer, (size_t)n) != n) result = 1;
        }
    }
    for (int i = 0; i < count; i++) close(files[i]);
    return result;
}
