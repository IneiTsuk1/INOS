/* man COMMAND: show its manual page, the text file /man/COMMAND. */
#include "libc.h"

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: man COMMAND\n");
        return 2;
    }
    char path[PATH_MAX];
    bool named = argv[1][0] != '\0' && strchr(argv[1], '/') == NULL &&
                 snprintf(path, sizeof(path), "/man/%s", argv[1]) < (int)sizeof(path);
    FILE *page = named ? fopen(path, "r") : NULL;
    if (page == NULL) {
        fprintf(stderr, "man: no manual page for %s\n", argv[1]);
        return 1;
    }
    char line[256];
    while (fgets(line, sizeof(line), page)) fputs(line, stdout);
    fclose(page);
    return 0;
}
