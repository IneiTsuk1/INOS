/* mount [DISK PATH [TYPE]]: list what is mounted, or mount a disk ("vda1",
   as in the list of the Disks app) at PATH. Root only. TYPE is ext2 or
   fat32; without it, whatever the disk holds. */
#include "libc.h"

int main(int argc, char **argv) {
    if (argc == 1) {
        char line[160];
        FILE *f = fopen("/proc/mounts", "r");
        if (f == NULL) {
            fprintf(stderr, "mount: /proc/mounts: %s\n", strerror(errno));
            return 1;
        }
        while (fgets(line, sizeof(line), f)) fputs(line, stdout);
        fclose(f);
        return 0;
    }
    if (argc != 3 && argc != 4) {
        fprintf(stderr, "Usage: mount [DISK PATH [TYPE]]\n");
        return 2;
    }
    if (mount(argv[1], argv[2], argc == 4 ? argv[3] : NULL) == 0) return 0;
    const char *why = errno == ENODEV ? "there is no such disk" :
                      errno == EBUSY ? "it is mounted already, or something else is mounted there" :
                      errno == EINVAL ? "it holds no file system that INOS knows" :
                      errno == EPERM ? "only root can do this" : strerror(errno);
    fprintf(stderr, "mount: %s: %s\n", argv[1], why);
    return 1;
}
