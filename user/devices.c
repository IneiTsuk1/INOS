/* devices [-w] [CLASS]: the devices of this machine, or those of one class such as
   disk. With -w it goes on, and prints them again each time something changes.
   (docs/app-api.md) */
#include "libc.h"
#include "device.h"

#define MOST 64

static bool show(const char *class) {
    static struct device all[MOST];
    int count = devices_list(class, all, MOST);
    if (count < 0) return false;
    printf("%-11s %-8s %-10s %s\n", "CLASS", "NAME", "STATE", "MODEL");
    for (int i = 0; i < count; i++) {
        const struct device *d = &all[i];
        printf("%-11s %-8s %-10s %s%s%s\n", d->class, d->name, d->state, d->model, d->parent[0] ? ", part of " : "", d->parent);
    }
    fflush(stdout);
    return true;
}

int main(int argc, char **argv) {
    bool again = argc > 1 && strcmp(argv[1], "-w") == 0;
    const char *class = argc > 1 + again ? argv[1 + again] : NULL;
    if (argc > 2 + again || (class && class[0] == '-')) {
        fprintf(stderr, "Usage: devices [-w] [CLASS]\n");
        return 2;
    }
    int watch = again ? devices_watch() : -1;
    do {
        if (!show(class) || (again && watch < 0)) {
            fprintf(stderr, "devices: %s\n", strerror(errno));
            return 1;
        }
    } while (again && devices_changed(watch) == 0);
    return 0;
}
