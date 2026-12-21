/* copy FROM TO: copy a file, then report how many bytes were copied. */
#include "libc.h"

int main(void) {
    char line[64];
    if (args(line, sizeof(line)) <= 0) {
        print("Usage: copy FROM TO\n");
        return 1;
    }
    /* Split "FROM TO" at the space. */
    char *to = line;
    while (*to != ' ' && *to != '\0') to++;
    if (*to != ' ') {
        print("Usage: copy FROM TO\n");
        return 1;
    }
    *to++ = '\0';
    const char *from = line;

    int in = open(from, O_RDONLY);
    if (in < 0) {
        print("copy: cannot open ");
        print(from);
        print("\n");
        return 1;
    }
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        print("copy: cannot write ");
        print(to);
        print("\n");
        close(in);
        return 1;
    }

    char buffer[1024];
    uint64_t total = 0;
    int64_t n;
    while ((n = read(in, buffer, sizeof(buffer))) > 0) {
        if (write_file(out, buffer, n) != n) {
            print("copy: the disk is full, or read-only\n");
            break;
        }
        total += n;
    }
    close(in);
    close(out);
    print("Copied ");
    print_number(total);
    print(" bytes to ");
    print(to);
    print("\n");
    return 0;
}
