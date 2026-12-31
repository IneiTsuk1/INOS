/* mount [-w|-r] [DISK PATH [TYPE]]: list what is mounted, or mount a disk
   ("vda1", as in the list of the Disks app) at PATH. Root only. TYPE is ext2,
   ext4, fat32, exfat or ntfs; without it, whatever the disk holds.
   A disk that is not marked as INOS's own can then only be read. -w: it may be
   changed all the same; -r: it may not, whoever's it is. */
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
    int flags = 0, option;
    while ((option = getopt(argc, argv, "wr")) != -1) {
        if (option == '?') flags = -1;
        else if (flags == 0) flags = option == 'w' ? MOUNT_WRITE : MOUNT_READ_ONLY;
        else flags = -1;                                /* both: which? */
        if (flags < 0) break;
    }
    int left = argc - optind;
    if (flags < 0 || (left != 2 && left != 3)) {
        fprintf(stderr, "Usage: mount [-w|-r] [DISK PATH [TYPE]]\n");
        return 2;
    }
    argv += optind;
    if (mount_flags(argv[0], argv[1], left == 3 ? argv[2] : NULL, flags) == 0) return 0;
    const char *why = errno == ENODEV ? "there is no such disk" :
                      errno == EBUSY ? "it is mounted already, or something else is mounted there" :
                      errno == EINVAL ? "it holds no file system that INOS knows" :
                      errno == EROFS ? "INOS can only read what is on it" :
                      errno == EPERM ? "only root can do this" : strerror(errno);
    fprintf(stderr, "mount: %s: %s\n", argv[0], why);
    return 1;
}
