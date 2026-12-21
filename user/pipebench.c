/* pipebench: how fast bytes go through a pipe from one process to
   another, with small and big writes. The child writes 8 MiB in blocks
   of the given size; the parent reads it all and checks every byte. */
#include "libc.h"

#define TOTAL (8 << 20)

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ll + t.tv_nsec;
}

static char block[65536];
static char got[65536];

/* Returns MB/s, or -1 if a byte came out wrong. */
static int64_t run(int size) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    int64_t start = now_ns();
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        for (int i = 0; i < size; i++) block[i] = (char)i;
        for (int sent = 0; sent < TOTAL; sent += size) {
            for (int done = 0; done < size;) {
                int n = (int)write(fds[1], block + done, size - done);
                if (n <= 0) _exit(1);
                done += n;
            }
        }
        _exit(0);
    }
    close(fds[1]);
    int64_t total = 0;
    bool right = true;
    for (;;) {
        int n = (int)read(fds[0], got, sizeof(got));
        if (n <= 0) break;
        for (int i = 0; i < n; i++) {
            if (got[i] != (char)((total + i) % size)) right = false;
        }
        total += n;
    }
    close(fds[0]);
    int status;
    waitpid(pid, &status, 0);
    int64_t ns = now_ns() - start;
    if (!right || total != TOTAL || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return -1;
    return ns > 0 ? (int64_t)TOTAL * 1000 / ns : 0;           /* bytes/ns * 1000 = MB/s */
}

int main(void) {
    int sizes[] = { 512, 4096, 65536 };
    int failures = 0;
    for (int i = 0; i < 3; i++) {
        int64_t mbs = run(sizes[i]);
        if (mbs < 0) {
            printf("pipe, %5d-byte writes: WRONG BYTES\n", sizes[i]);
            failures++;
        } else {
            printf("pipe, %5d-byte writes: %d MB/s\n", sizes[i], (int)mbs);
        }
    }
    return failures;
}
