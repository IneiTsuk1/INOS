/* module: list the kernel's modules, or add and take out one (docs/modules.md).
     module                  what is loaded: name, bytes, what it does
     module load NAME|FILE   /lib/modules/NAME.ko, or the file if there is a / in it
     module unload NAME
   Root only, but for the list. */
#include "libc.h"

static int list(void) {
    char line[160];
    FILE *f = fopen("/proc/modules", "r");
    if (f == NULL) {
        fprintf(stderr, "module: /proc/modules: %s\n", strerror(errno));
        return 1;
    }
    while (fgets(line, sizeof(line), f)) fputs(line, stdout);
    fclose(f);
    return 0;
}

static const char *reason(void) {
    switch (errno) {
    case EKEYREJECTED: return "refused: it has no good signature";
    case ENOEXEC:      return "it was not built for this kernel";
    case EEXIST:       return "it is loaded already, or something it adds is there already";
    case EBUSY:        return "it has to stay until the machine is switched off";
    case EPERM:        return "only root can do this";
    default:           return strerror(errno);
    }
}

int main(int argc, char **argv) {
    if (argc == 1) return list();
    int result;
    if (argc == 3 && strcmp(argv[1], "load") == 0) {
        char path[PATH_MAX];
        int n = snprintf(path, sizeof(path), strchr(argv[2], '/') ? "%s" : "/lib/modules/%s.ko", argv[2]);
        if (n >= (int)sizeof(path)) {
            fprintf(stderr, "module: that name is too long\n");
            return 1;
        }
        result = module_load(path);
    } else if (argc == 3 && strcmp(argv[1], "unload") == 0) {
        result = module_unload(argv[2]);
        if (result < 0 && errno == ENOENT) {
            fprintf(stderr, "module: %s: it is not loaded\n", argv[2]);
            return 1;
        }
    } else {
        fprintf(stderr, "Usage: module [load NAME|FILE | unload NAME]\n");
        return 2;
    }
    if (result == 0) return 0;
    fprintf(stderr, "module: %s: %s\n", argv[2], reason());
    return 1;
}
