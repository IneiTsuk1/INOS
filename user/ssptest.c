/* ssptest: check the stack canaries in programs (item 73).
   A child overruns a buffer on its stack, as a careless strcpy would;
   the check at the end of the function must catch it before it returns,
   ending the child with SIGABRT. */
#include "libc.h"

static int passed, failed;

static void check(bool ok, const char *what) {
    printf("  %s  %s\n", ok ? "ok    " : "FAILED", what);
    if (ok) passed++;
    else failed++;
}

extern uintptr_t __stack_chk_guard;

/* Copies `length` bytes into a 16-byte buffer: more than 16 overruns it.
   noinline, and the copy goes through a volatile pointer, so the compiler
   can neither see the overrun nor leave it out. */
static __attribute__((noinline)) int fill(size_t length) {
    char buffer[16];
    volatile char *p = buffer;
    for (size_t i = 0; i < length; i++) p[i] = 'A';
    return buffer[0];
}

/* Runs `length` in a child; its wait status. */
static int in_child(size_t length) {
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open("/dev/null", O_WRONLY);   /* keep the child's message out of the log */
        if (fd >= 0) dup2(fd, 2);
        fill(length);
        _exit(0);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return -1;
    return status;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "guard") == 0) {
        printf("%lx\n", (unsigned long)__stack_chk_guard);
        return 0;
    }
    printf("Stack canaries in programs:\n");
    check(__stack_chk_guard != 0 && (__stack_chk_guard & 0xFF) == 0,
          "the guard is random, with a 0 lowest byte");

    int status = in_child(16);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a buffer filled to its end is fine");

    status = in_child(64);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT,
          "an overrun past the canary ends the program with SIGABRT");

    /* A new program gets a new guard: run this one again and compare. */
    int pipe_ends[2];
    uintptr_t other = 0;
    if (pipe(pipe_ends) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            dup2(pipe_ends[1], 1);
            char *args[] = { "ssptest", "guard", NULL };
            execv("/bin/ssptest", args);
            _exit(127);
        }
        close(pipe_ends[1]);
        char text[32] = "";
        ssize_t got = read(pipe_ends[0], text, sizeof(text) - 1);
        if (got > 0) text[got] = '\0';
        close(pipe_ends[0]);
        waitpid(pid, NULL, 0);
        other = (uintptr_t)strtoull(text, NULL, 16);
    }
    check(other != 0 && other != __stack_chk_guard, "execve gives a program a new guard");

    printf("ssptest: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
