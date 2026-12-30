/* mkfs [-y] [-L LABEL] DISK: make a new, empty file system on DISK (ext3; ext2 if it
   is smaller than 32 MiB). What was on it is lost. Root only. Without -L it gets the
   label inos-data, with which INOS may change it (docs/storage.md). -y: do not ask. */
#include "libc.h"
#include "account.h"
#include "mkext.h"
#include "storage.h"
#include "sys/random.h"

static bool write_disk(void *context, uint64_t sector, uint32_t count, const void *data) {
    return disk_write(context, sector, count, data) == (ssize_t)count;
}

int main(int argc, char **argv) {
    static struct volume volumes[32];
    const char *label = "inos-data", *why = "there is no such disk";
    bool sure = false;
    int option;
    while ((option = getopt(argc, argv, "yL:")) != -1) {
        if (option == 'y') sure = true;
        else if (option == 'L' && strlen(optarg) <= MKEXT_LABEL_MOST) label = optarg;
        else optind = argc;
    }
    if (argc - optind != 1) {
        fprintf(stderr, "Usage: mkfs [-y] [-L LABEL] DISK\n");
        return 2;
    }
    char *name = argv[optind];
    int count = volumes_list(volumes, 32);
    for (int i = 0; i < count; i++) {
        const struct volume *v = &volumes[i];
        if (strcmp(v->name, name) != 0) continue;
        if (volume_in_use(volumes, count, name)) {
            why = "it is in use: unmount it first";
            break;
        }
        if (!sure) {
            char answer[32];
            printf("Everything on %s (%lu MiB) will be lost. Type its name to go on: ", name, v->kb / 1024);
            fflush(stdout);
            if (account_read_line(NULL, answer, sizeof(answer), false) != 0 || strcmp(answer, name) != 0) {
                why = "nothing was changed";
                break;
            }
        }
        uint8_t random[32];
        if (getrandom(random, sizeof(random), 0) != (ssize_t)sizeof(random)) {
            why = "there are no random numbers";
            break;
        }
        errno = 0;
        why = mkext((uint64_t)v->kb * 2, write_disk, name, label, (uint32_t)time(NULL), random);
        if (why == NULL) return 0;
        if (errno == EBUSY) why = "it is in use: unmount it first";
        if (errno == EPERM) why = "only root can do this";
        break;
    }
    fprintf(stderr, "mkfs: %s: %s\n", name, why);
    return 1;
}
