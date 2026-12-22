/* sort [-r] [-n] [-u] [FILE...]: sort lines. -n by their numbers, -r
   backwards, -u drops repeated lines. */
#include "libc.h"

static bool reverse, numeric, unique;

static int compare(const void *pa, const void *pb) {
    const char *a = *(char *const *)pa, *b = *(char *const *)pb;
    int c;
    if (numeric) {
        double x = strtod(a, NULL), y = strtod(b, NULL);
        c = x < y ? -1 : x > y ? 1 : strcmp(a, b);
    } else {
        c = strcmp(a, b);
    }
    return reverse ? -c : c;
}

static char **lines;
static size_t count, room;

static bool read_lines(FILE *in) {
    char *line = NULL;
    size_t size = 0;
    ssize_t n;
    while ((n = getline(&line, &size, in)) >= 0) {
        if (n > 0 && line[n - 1] == '\n') line[n - 1] = '\0';
        if (count == room) {
            room = room ? room * 2 : 256;
            char **bigger = realloc(lines, room * sizeof(char *));
            if (bigger == NULL) return false;
            lines = bigger;
        }
        lines[count] = strdup(line);
        if (lines[count] == NULL) return false;
        count++;
    }
    free(line);
    return true;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "rnu")) != -1) {
        if (c == 'r') reverse = true;
        else if (c == 'n') numeric = true;
        else if (c == 'u') unique = true;
        else return 2;
    }
    bool ok = true;
    if (optind == argc) ok = read_lines(stdin);
    for (int i = optind; i < argc && ok; i++) {
        FILE *f = fopen(argv[i], "r");
        if (f == NULL) {
            fprintf(stderr, "sort: %s: %s\n", argv[i], strerror(errno));
            return 2;
        }
        ok = read_lines(f);
        fclose(f);
    }
    if (!ok) {
        fprintf(stderr, "sort: out of memory\n");
        return 2;
    }
    qsort(lines, count, sizeof(char *), compare);
    setvbuf(stdout, NULL, _IOFBF, 0);
    for (size_t i = 0; i < count; i++) {
        if (unique && i > 0 && compare(&lines[i - 1], &lines[i]) == 0) continue;
        puts(lines[i]);
    }
    return 0;
}
