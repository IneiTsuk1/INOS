/* wc [-l] [-w] [-c] [FILE...]: count lines, words and bytes (all three
   if no option says which), with a total for more than one file. */
#include "libc.h"

static bool show_lines, show_words, show_bytes;

/* One count alone prints bare ("wc -l < f" gives "12"); several line up. */
static void print_counts(long lines, long words, long bytes, const char *name) {
    int width = show_lines + show_words + show_bytes == 1 && name == NULL ? 0 : 8;
    const char *gap = "";
    long values[3] = { lines, words, bytes };
    bool shown[3] = { show_lines, show_words, show_bytes };
    for (int i = 0; i < 3; i++) {
        if (!shown[i]) continue;
        printf("%s%*ld", gap, width, values[i]);
        if (width == 0) gap = " ";
    }
    if (name) printf(" %s", name);
    putchar('\n');
}

static int count(FILE *in, const char *name, long *total) {
    long lines = 0, words = 0, bytes = 0;
    bool in_word = false;
    char buffer[4096];
    size_t n;
    while ((n = fread(buffer, 1, sizeof(buffer), in)) > 0) {
        bytes += (long)n;
        for (size_t i = 0; i < n; i++) {
            if (buffer[i] == '\n') lines++;
            bool space = isspace((unsigned char)buffer[i]);
            if (!space && !in_word) words++;
            in_word = !space;
        }
    }
    if (ferror(in)) {
        fprintf(stderr, "wc: %s: %s\n", name ? name : "standard input", strerror(errno));
        return 1;
    }
    print_counts(lines, words, bytes, name);
    total[0] += lines, total[1] += words, total[2] += bytes;
    return 0;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "lwc")) != -1) {
        if (c == 'l') show_lines = true;
        else if (c == 'w') show_words = true;
        else if (c == 'c') show_bytes = true;
        else return 2;
    }
    if (!show_lines && !show_words && !show_bytes) show_lines = show_words = show_bytes = true;
    long total[3] = { 0, 0, 0 };
    if (optind == argc) return count(stdin, NULL, total);
    int result = 0;
    for (int i = optind; i < argc; i++) {
        FILE *f = fopen(argv[i], "r");
        if (f == NULL) {
            fprintf(stderr, "wc: %s: %s\n", argv[i], strerror(errno));
            result = 1;
            continue;
        }
        result |= count(f, argv[i], total);
        fclose(f);
    }
    if (argc - optind > 1) print_counts(total[0], total[1], total[2], "total");
    return result;
}
