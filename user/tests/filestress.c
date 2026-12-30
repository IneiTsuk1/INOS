/* filestress DIR [ROUNDS [WRITERS]]: several programs write files in DIR at
   once. Each makes a file under a temporary name, writes it in odd pieces,
   gives it its real name, reads an older one back and deletes the oldest;
   now and then it makes and removes a directory and a link, or cuts a file
   short and writes it again.
   "filestress verify DIR" checks what is there, also after a crash in the
   middle of all that: every byte of a file must be its own, and a file with
   its real name must be complete. On a file system with a journal both
   hold whenever the power goes.
   Exits with the number of failures. */
#include "libc.h"

#define KEEP 6                          /* finished files that each writer leaves */
static int failures;
static unsigned char block[8192];

static void fail(const char *what, const char *path) {
    printf("  %-40s FAILED: %s\n", what, path);
    failures++;
}

static unsigned char pattern(unsigned seed, long i) {
    return (unsigned char)(seed * 31 + (unsigned long)i * 7 + ((unsigned long)i >> 8) * 13 + 1);
}

/* Mostly small, some with blocks of pointers. */
static long size_of(unsigned seed) {
    unsigned h = seed * 2654435761u >> 8;
    return h % 8 == 0 ? 100000 + (long)(h % 200000) : (long)(h % 20000);
}

/* Is the open file `length` bytes of the pattern (any length if < 0)? */
static bool right(int f, unsigned seed, long length) {
    long at = 0, n;
    while ((n = (long)read(f, block, sizeof(block))) > 0) {
        for (long i = 0; i < n; i++) if (block[i] != pattern(seed, at + i)) return false;
        at += n;
    }
    return n == 0 && (length < 0 ? at <= size_of(seed) : at == length);
}

static bool check_file(const char *path, unsigned seed, long length) {
    int f = open(path, O_RDONLY);
    if (f < 0) return false;
    bool ok = right(f, seed, length);
    close(f);
    return ok;
}

static bool make_file(const char *path, unsigned seed, long length) {
    int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f < 0) return false;
    bool ok = true;
    for (long at = 0; at < length && ok; ) {
        long n = 500 + (long)((seed + (unsigned long)at) * 97 % 7000);
        if (n > length - at) n = length - at;
        for (long i = 0; i < n; i++) block[i] = pattern(seed, at + i);
        ok = write(f, block, (size_t)n) == n;
        at += n;
    }
    close(f);
    return ok;
}

static void writer(const char *dir, int id, int rounds) {
    char temporary[128], name[128], other[128];
    snprintf(temporary, sizeof(temporary), "%s/fstress/w%d.new", dir, id);
    for (int round = 0; round < rounds; round++) {
        unsigned seed = (unsigned)(id * 1000 + round);
        snprintf(name, sizeof(name), "%s/fstress/f%u.dat", dir, seed);
        if (round % 5 == 4 && !make_file(temporary, seed, size_of(seed) / 2)) fail("write half", temporary);
        if (!make_file(temporary, seed, size_of(seed))) fail("write", temporary);
        if (rename(temporary, name) != 0) fail("rename", name);
        if (round >= 1) {
            snprintf(other, sizeof(other), "%s/fstress/f%u.dat", dir, seed - 1);
            if (!check_file(other, seed - 1, size_of(seed - 1))) fail("read back", other);
        }
        if (round >= KEEP) {
            snprintf(other, sizeof(other), "%s/fstress/f%u.dat", dir, seed - KEEP);
            if (unlink(other) != 0) fail("delete", other);
        }
        if (round % 4 == 3) {
            snprintf(other, sizeof(other), "%s/fstress/d%d", dir, id);
            if (mkdir(other, 0755) != 0) fail("mkdir", other);
            snprintf(other, sizeof(other), "%s/fstress/d%d/l", dir, id);
            bool linked = link(name, other) == 0;           /* FAT has no links */
            if (linked && !check_file(other, seed, size_of(seed))) fail("read the link", other);
            if (linked && unlink(other) != 0) fail("delete the link", other);
            snprintf(other, sizeof(other), "%s/fstress/d%d", dir, id);
            if (rmdir(other) != 0) fail("rmdir", other);
        }
    }
}

/* Check every file whose name says what must be in it. */
static int verify(const char *dir) {
    char path[320];
    snprintf(path, sizeof(path), "%s/fstress", dir);
    DIR *d = opendir(path);
    if (d == NULL) {
        printf("filestress: nothing in %s\n", dir);
        return 0;
    }
    int checked = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] != 'f') continue;
        unsigned seed = (unsigned)atoi(e->d_name + 1);
        snprintf(path, sizeof(path), "%s/fstress/%s", dir, e->d_name);
        if (!check_file(path, seed, size_of(seed))) fail("complete and right", path);
        checked++;
    }
    closedir(d);
    printf("filestress: %d files checked, %d wrong\n", checked, failures);
    return failures;
}

int main(void) {
    char arguments[128], dir[96] = "/tmp";
    args(arguments, sizeof(arguments));
    bool only_verify = false;
    int rounds = 12, writers = 4, field = 0;
    for (char *word = strtok(arguments, " "); word; word = strtok(NULL, " ")) {
        if (field == 0 && strcmp(word, "verify") == 0) { only_verify = true; continue; }
        if (field == 0) snprintf(dir, sizeof(dir), "%s", word);
        if (field == 1) rounds = atoi(word);
        if (field == 2) writers = atoi(word);
        field++;
    }
    if (only_verify) return verify(dir);
    if (rounds < 1 || writers < 1 || writers > 8) {
        printf("usage: filestress [verify] DIR [ROUNDS [WRITERS]]\n");
        return 1;
    }
    char path[128];
    snprintf(path, sizeof(path), "%s/fstress", dir);
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        printf("filestress: cannot make %s\n", path);
        return 1;
    }
    pid_t pids[8];
    fflush(stdout);
    for (int i = 0; i < writers; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            writer(dir, i + 1, rounds);
            fflush(stdout);
            _exit(failures > 100 ? 100 : failures);
        }
        if (pids[i] < 0) fail("fork", dir);
    }
    for (int i = 0; i < writers; i++) {
        int status;
        if (pids[i] < 0) continue;
        if (waitpid(pids[i], &status, 0) != pids[i] || !WIFEXITED(status)) fail("a writer", "it did not end well");
        else failures += WEXITSTATUS(status);
    }
    return verify(dir);
}
