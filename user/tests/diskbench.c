/* diskbench DIR [MiB]: how fast a file system writes and reads a big
   file in 4 KiB pieces. It writes DIR/dbench.dat (4 MiB if not
   given), reads it back twice checking every byte, and deletes it.
   Prints MB/s for each. Run "cache drop" first for a cold first read. */
#include "libc.h"

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ll + t.tv_nsec;
}

static unsigned char block[4096];

static unsigned char pattern(uint64_t i) {
    return (unsigned char)(i * 13 + (i >> 12));
}

static void report(const char *what, int64_t bytes, int64_t ns) {
    int64_t kb_per_s = ns > 0 ? bytes * 1000000 / ns : 0;   /* bytes/ns * 1e9 / 1e3 */
    printf("  %-30s %4lld.%lld MB/s\n", what, (long long)(kb_per_s / 1000), (long long)(kb_per_s % 1000 / 100));
}

int main(void) {
    char arguments[128];
    args(arguments, sizeof(arguments));
    char dir[96] = "/tmp";
    long mib = 4;
    if (arguments[0]) {
        int n = 0;
        while (arguments[n] && arguments[n] != ' ' && n < 95) { dir[n] = arguments[n]; n++; }
        dir[n] = '\0';
        if (arguments[n] == ' ') mib = atoi(arguments + n + 1);
    }
    if (mib <= 0) mib = 4;
    char path[128];
    snprintf(path, sizeof(path), "%s/dbench.dat", dir);
    int64_t total = (int64_t)mib << 20;

    int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f < 0) {
        printf("diskbench: cannot make %s\n", path);
        return 1;
    }
    int64_t start = now_ns();
    for (int64_t at = 0; at < total; at += sizeof(block)) {
        for (size_t i = 0; i < sizeof(block); i++) block[i] = pattern(at + i);
        if (write(f, block, sizeof(block)) != (int64_t)sizeof(block)) {
            printf("diskbench: write failed at %lld\n", (long long)at);
            close(f);
            unlink(path);
            return 1;
        }
    }
    close(f);
    report("write 4 KiB pieces", total, now_ns() - start);

    bool right = true;
    for (int pass = 1; pass <= 2; pass++) {
        f = open(path, O_RDONLY);
        if (f < 0) return 1;
        start = now_ns();
        int64_t at = 0, n;
        while ((n = read(f, block, sizeof(block))) > 0) {
            for (int64_t i = 0; i < n; i++) if (block[i] != pattern(at + i)) right = false;
            at += n;
        }
        int64_t ns = now_ns() - start;
        close(f);
        if (at != total) right = false;
        report(pass == 1 ? "read it back" : "read it again", total, ns);
    }
    unlink(path);
    printf("diskbench: %s\n", right ? "every byte right" : "WRONG BYTES");
    return right ? 0 : 1;
}
