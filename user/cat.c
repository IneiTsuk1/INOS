/* cat [FILE...]: print files, or with no files, standard input. */
#include "syscall.h"

/* Copy everything from file descriptor `from` to standard output. */
static int copy_out(int from) {
    char buffer[512];
    int64_t n;
    while ((n = read(from, buffer, sizeof(buffer))) > 0) {
        write_file(STDOUT, buffer, n);
    }
    return n < 0 ? 1 : 0;               /* n is 0 at the end, -1 on an error */
}

int main(void) {
    char list[64];
    if (args(list, sizeof(list)) <= 0) {
        return copy_out(STDIN);         /* "ls | run cat", or typed lines */
    }
    int result = 0;
    /* The arguments are one string: split it at the spaces. */
    char *name = list;
    while (*name) {
        char *end = name;
        while (*end && *end != ' ') end++;
        char after = *end;
        *end = '\0';
        int file = open(name, OPEN_READ);
        if (file < 0) {
            print_error("cat: cannot open ");
            print_error(name);
            print_error("\n");
            result = 1;
        } else {
            if (copy_out(file) != 0) result = 1;
            close(file);
        }
        name = after ? end + 1 : end;
    }
    return result;
}
