/* umount PATH: put everything on the disk that is mounted at PATH, and take
   it away. Root only. */
#include "libc.h"

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: umount PATH\n");
        return 2;
    }
    if (umount(argv[1]) == 0) return 0;
    const char *why = errno == EBUSY ? "it is in use: a program has a file open there" :
                      errno == EINVAL ? "nothing is mounted there" :
                      errno == EPERM ? "only root can do this" : strerror(errno);
    fprintf(stderr, "umount: %s: %s\n", argv[1], why);
    return 1;
}
