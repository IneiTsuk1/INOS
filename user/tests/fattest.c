/* fattest DIR: checks writing files in DIR, on any disk: "fattest /fat"
   for FAT32, "fattest /home" for ext2. It makes DIR/ftest with 40 small
   files (more than one directory cluster holds), a 100000-byte file
   written in odd pieces, a file with a hole, renames and deletes, and
   leaves ftest/big.dat and ftest/sub/moved.txt behind.
   "fattest verify DIR" checks those again (after "cache drop", they come
   from the disk itself). Exits with the number of failures. */
#include "libc.h"

static int failures;
static char path[128], path2[128];

static void check(bool ok, const char *what) {
    printf("  %-48s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

static const char *at(const char *dir, const char *name) {
    snprintf(path, sizeof(path), "%s/ftest/%s", dir, name);
    return path;
}

static unsigned char pattern(uint64_t i) {
    return (unsigned char)(i * 7 + (i >> 9));
}

static bool verify_big(const char *dir) {
    int f = open(at(dir, "big.dat"), O_RDONLY);
    if (f < 0) return false;
    static unsigned char buffer[4096];
    uint64_t total = 0;
    int64_t n;
    bool ok = true;
    while ((n = read(f, buffer, sizeof(buffer))) > 0) {
        for (int64_t i = 0; i < n; i++) if (buffer[i] != pattern(total + i)) ok = false;
        total += n;
    }
    close(f);
    return ok && total == 100000;
}

static bool file_is(const char *p, const char *text) {
    char buffer[64] = {0};
    int f = open(p, O_RDONLY);
    if (f < 0) return false;
    int64_t n = read(f, buffer, sizeof(buffer) - 1);
    close(f);
    return n == (int64_t)strlen(text) && memcmp(buffer, text, n) == 0;
}

/* Does readdir find exactly `name` in `p`? */
static bool has_entry(const char *p, const char *name) {
    DIR *d = opendir(p);
    if (d == NULL) return false;
    bool found = false;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, name) == 0) found = true;
    }
    closedir(d);
    return found;
}

/* How many entries opendir and readdir find in `p`, without . and .. */
static int count_entries(const char *p) {
    DIR *d = opendir(p);
    if (d == NULL) return -1;
    int count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) count++;
    }
    closedir(d);
    return count;
}

static int verify(const char *dir) {
    printf("Checking %s/ftest again:\n", dir);
    check(verify_big(dir), "big.dat still holds its 100000 bytes");
    check(file_is(at(dir, "sub/moved.txt"), "file 07\n"), "sub/moved.txt still holds its text");
    return failures;
}

int main(void) {
    char arguments[64];
    args(arguments, sizeof(arguments));
    if (strncmp(arguments, "verify ", 7) == 0) return verify(arguments + 7);
    const char *dir = arguments[0] ? arguments : "/fat";
    printf("Writing in %s:\n", dir);

    snprintf(path2, sizeof(path2), "%s/ftest", dir);
    check(mkdir(path2, 0755) == 0, "mkdir ftest");

    /* 40 files: a 512-byte cluster holds 16 entries, so the directory grows. */
    bool made = true;
    for (int i = 0; i < 40; i++) {
        char name[16], text[16];
        snprintf(name, sizeof(name), "f%02d.txt", i);
        snprintf(text, sizeof(text), "file %02d\n", i);
        int f = open(at(dir, name), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (f < 0 || write_file(f, text, strlen(text)) != (int64_t)strlen(text)) made = false;
        close(f);
    }
    check(made, "create 40 files");
    snprintf(path2, sizeof(path2), "%s/ftest", dir);
    check(count_entries(path2) == 40, "readdir finds all 40");
    check(file_is(at(dir, "f39.txt"), "file 39\n"), "the last one reads back");

    /* A big file, in pieces that never line up with clusters. */
    static unsigned char big[100000];
    for (int i = 0; i < (int)sizeof(big); i++) big[i] = pattern(i);
    int f = open(at(dir, "big.dat"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    bool written = f >= 0;
    for (int done = 0; written && done < (int)sizeof(big); done += 777) {
        int piece = sizeof(big) - done < 777 ? sizeof(big) - done : 777;
        if (write_file(f, big + done, piece) != piece) written = false;
    }
    close(f);
    struct stat st;
    check(written && stat(at(dir, "big.dat"), &st) == 0 && st.st_size == 100000,
          "write 100000 bytes in 777-byte pieces");
    check(verify_big(dir), "they read back right");

    /* Overwrite in the middle, through seek; the size stays. */
    f = open(at(dir, "big.dat"), O_WRONLY | O_CREAT, 0644);
    lseek(f, 50000, SEEK_SET);
    unsigned char same_bytes[600];
    for (int i = 0; i < 600; i++) same_bytes[i] = pattern(50000 + i);
    check(write_file(f, same_bytes, 600) == 600, "overwrite 600 bytes in the middle");
    close(f);
    check(stat(at(dir, "big.dat"), &st) == 0 && st.st_size == 100000 && verify_big(dir),
          "same size, same bytes");

    /* A hole: writing past the end leaves zeroes in between. */
    f = open(at(dir, "hole.dat"), O_WRONLY | O_CREAT, 0644);
    lseek(f, 3000, SEEK_SET);
    write_file(f, "end", 3);
    close(f);
    f = open(at(dir, "hole.dat"), O_RDONLY);
    static char back[3003];
    int64_t n = read(f, back, sizeof(back));
    close(f);
    bool zeros = n == 3003 && memcmp(back + 3000, "end", 3) == 0;
    for (int i = 0; i < 3000 && zeros; i++) if (back[i] != 0) zeros = false;
    check(zeros, "a hole reads as zeroes");

    /* Opening for writing empties the file. */
    f = open(at(dir, "hole.dat"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    write_file(f, "short", 5);
    close(f);
    check(stat(at(dir, "hole.dat"), &st) == 0 && st.st_size == 5, "rewrite: 3003 bytes become 5");

    /* Rename, and move into a new directory. */
    snprintf(path2, sizeof(path2), "%s/ftest/sub", dir);
    check(mkdir(path2, 0755) == 0, "mkdir ftest/sub");
    snprintf(path2, sizeof(path2), "%s/ftest/sub/moved.txt", dir);
    check(rename(at(dir, "f07.txt"), path2) == 0, "move f07.txt into sub as moved.txt");
    check(stat(at(dir, "f07.txt"), &st) < 0 && file_is(path2, "file 07\n"), "it is there, not here");

    /* Delete the rest. */
    bool removed = true;
    for (int i = 0; i < 40; i++) {
        char name[16];
        snprintf(name, sizeof(name), "f%02d.txt", i);
        if (i != 7 && unlink(at(dir, name)) != 0) removed = false;
    }
    check(removed && unlink(at(dir, "hole.dat")) == 0, "delete 40 files");
    snprintf(path2, sizeof(path2), "%s/ftest/sub", dir);
    check(rmdir(path2) < 0 && errno == ENOTEMPTY, "a directory with files cannot be removed");
    snprintf(path2, sizeof(path2), "%s/ftest", dir);
    check(count_entries(path2) == 2, "big.dat and sub are left");

    /* Long names (on FAT32: VFAT long-name entries and an 8.3 alias). */
    int lf = open(at(dir, "much-too-long.name"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    check(lf >= 0 && write(lf, "long", 4) == 4, "a name longer than 8.3 can be made");
    if (lf >= 0) close(lf);
    snprintf(path2, sizeof(path2), "%s/ftest", dir);
    check(has_entry(path2, "much-too-long.name"), "readdir shows the long name as typed");
    check(file_is(at(dir, "much-too-long.name"), "long"), "it reads back by its long name");
    snprintf(path2, sizeof(path2), "%s/ftest/A Long Name With Spaces.text", dir);
    check(rename(at(dir, "much-too-long.name"), path2) == 0, "rename it to a longer name with spaces");
    check(file_is(path2, "long") && open(at(dir, "much-too-long.name"), O_RDONLY) < 0,
          "only the new name is left");
    lf = open(at(dir, "MixedCase.Txt"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (lf >= 0) close(lf);
    snprintf(path, sizeof(path), "%s/ftest", dir);
    check(has_entry(path, "MixedCase.Txt"), "a mixed-case name keeps its case");
    check(unlink(path2) == 0 && unlink(at(dir, "MixedCase.Txt")) == 0, "delete them");
    snprintf(path2, sizeof(path2), "%s/ftest", dir);
    check(count_entries(path2) == 2, "and only big.dat and sub are left");
    printf("fattest: %d failure%s\n", failures, failures == 1 ? "" : "s");
    return failures;
}
