/* chmod MODE FILE...: change permissions (item 71). MODE is octal (755,
   4755) or symbolic: [ugoa]*[+-=][rwxst]*, several joined by commas
   (u+x, go-w, a=r, u=rwx,go=rx). Only a file's owner, or root, may. */
#include "libc.h"

/* The new mode from `text` and the old one; -1 if `text` is no mode. */
static long parse_mode(const char *text, mode_t old, bool directory) {
    if (*text >= '0' && *text <= '7') {
        char *end;
        long value = strtol(text, &end, 8);
        return *end == '\0' && value <= 07777 ? value : -1;
    }
    mode_t mode = old & 07777;
    const char *p = text;
    while (*p) {
        mode_t who = 0;
        for (; *p == 'u' || *p == 'g' || *p == 'o' || *p == 'a'; p++) {
            who |= *p == 'u' ? 04700 : *p == 'g' ? 02070 : *p == 'o' ? 01007 : 07777;
        }
        bool all = who == 0;
        if (all) who = 07777;                    /* no letters: everyone, less the umask */
        if (*p != '+' && *p != '-' && *p != '=') return -1;
        while (*p == '+' || *p == '-' || *p == '=') {
            char op = *p++;
            mode_t bits = 0;
            for (; *p && *p != ',' && *p != '+' && *p != '-' && *p != '='; p++) {
                switch (*p) {
                case 'r': bits |= 0444; break;
                case 'w': bits |= 0222; break;
                case 'x': bits |= 0111; break;
                case 'X': if (directory || (old & 0111)) bits |= 0111; break;
                case 's': bits |= 06000; break;
                case 't': bits |= 01000; break;
                default: return -1;
                }
            }
            bits &= who;
            if (all) {
                mode_t mask = umask(0);
                umask(mask);
                bits &= ~mask;
            }
            if (op == '+') mode |= bits;
            else if (op == '-') mode &= ~bits;
            else mode = (mode & ~(who & 07777)) | bits;
        }
        if (*p == ',') p++;
        else if (*p) return -1;
    }
    return mode;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: chmod MODE FILE...\n");
        return 2;
    }
    int status = 0;
    for (int i = 2; i < argc; i++) {
        struct stat st;
        if (stat(argv[i], &st) != 0) {
            fprintf(stderr, "chmod: %s: %s\n", argv[i], strerror(errno));
            status = 1;
            continue;
        }
        long mode = parse_mode(argv[1], st.st_mode, S_ISDIR(st.st_mode));
        if (mode < 0) {
            fprintf(stderr, "chmod: invalid mode: %s\n", argv[1]);
            return 2;
        }
        if (chmod(argv[i], (mode_t)mode) != 0) {
            fprintf(stderr, "chmod: %s: %s\n", argv[i], strerror(errno));
            status = 1;
        }
    }
    return status;
}
