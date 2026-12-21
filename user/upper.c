/* upper: copy standard input to standard output in capital letters.
   A filter, like grep: "ls | run upper", or type lines and press Ctrl+D. */
#include "syscall.h"

int main(void) {
    char buffer[256];
    int64_t n;
    while ((n = read(STDIN, buffer, sizeof(buffer))) > 0) {
        for (int64_t i = 0; i < n; i++) {
            if (buffer[i] >= 'a' && buffer[i] <= 'z') buffer[i] -= 32;
        }
        write_file(STDOUT, buffer, n);
    }
    return 0;
}
