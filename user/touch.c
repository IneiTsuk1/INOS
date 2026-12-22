/* touch FILE...: make each file that does not exist yet, empty. (inos
   has no call to set a file's times, so existing files are left as they
   are.) */
#include "libc.h"

int main(int argc, char **argv) {
    int result = 0;
    for (int i = 1; i < argc; i++) {
        int fd = open(argv[i], O_WRONLY | O_CREAT, 0644);
        if (fd < 0) {
            fprintf(stderr, "touch: %s: %s\n", argv[i], strerror(errno));
            result = 1;
        } else {
            close(fd);
        }
    }
    return result;
}
