/* posixtest: checks the POSIX system calls through the C library: fork
   and copy-on-write, execve with argv and the environment, waitpid and
   its status macros, mmap/mprotect/brk, sigaction and signal masks,
   stopping and continuing, alarm, the clocks, ids, links and errno.
   Prints what it checks; exits with the number of failures.
   "posixtest args A B" is the program execve runs: it checks its argv
   and environment and exits with 33. */
#include "libc.h"
#include "sys/syscall.h"            /* syscall(): the kernel's own answer */

static int failures;

static void check(bool ok, const char *what) {
    printf("  %-52s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

/* Run fn in a child made by fork, and give its wait status. */
static int in_child(int (*fn)(void)) {
    pid_t pid = fork();
    if (pid == 0) _exit(fn());
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return -1;
    return status;
}

/* ---- Processes ---- */

static int child_exits_7(void) { return 7; }

static int child_crashes(void) {
    *(volatile int *)16 = 1;
    return 0;
}

static void test_fork(void) {
    printf("fork, waitpid, getppid:\n");
    pid_t me = getpid();
    int fds[2];
    pipe(fds);
    pid_t pid = fork();
    if (pid == 0) {
        /* The child: tell the parent what getppid says. */
        pid_t parent = getppid();
        write(fds[1], &parent, sizeof(parent));
        _exit(5);
    }
    pid_t told = 0;
    read(fds[0], &told, sizeof(told));
    close(fds[0]);
    close(fds[1]);
    check(pid > 0 && pid != me, "fork gives the parent the child's id");
    check(told == me, "the child's getppid is the parent");
    int status;
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 5,
          "waitpid: WIFEXITED, WEXITSTATUS 5");
    status = in_child(child_crashes);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, "a crash: WIFSIGNALED with SIGSEGV");
    check(waitpid(-1, &status, 0) < 0 && errno == ECHILD, "no children left: ECHILD");

    /* WNOHANG: 0 while it runs, then its id. */
    pid = fork();
    if (pid == 0) {
        usleep(50000);
        _exit(1);
    }
    check(waitpid(pid, &status, WNOHANG) == 0, "WNOHANG gives 0 while it runs");
    check(waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 1, "then it is collected");
    check(WEXITSTATUS(in_child(child_exits_7)) == 7, "a forked function's result is its exit code");

    /* getpid is kept by the library: fork's child must get its own. */
    pid_t self = getpid();
    pid = fork();
    if (pid == 0) _exit(getpid() != self && getpid() == (pid_t)syscall(SYS_GETPID) ? 0 : 1);
    check(pid > 0 && waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 0,
          "fork's child has its own getpid");

    /* An orphan: its parent ends first, and its getppid becomes 0 (the
       kernel adopts it). It reports through a pipe. */
    int report[2];
    pipe(report);
    pid = fork();
    if (pid == 0) {
        if (fork() == 0) {
            char got = 'n';
            for (int i = 0; i < 100 && got == 'n'; i++) {
                if (getppid() == 0) got = 'y';
                else usleep(10000);
            }
            write(report[1], &got, 1);
            _exit(0);
        }
        _exit(0);                               /* the parent goes first */
    }
    close(report[1]);
    waitpid(pid, &status, 0);
    char got = 0;
    check(read(report[0], &got, 1) == 1 && got == 'y', "an orphan's getppid becomes 0");
    close(report[0]);

    /* System calls run with interrupts on, and a kill that comes during
       one waits for its end: a child that does nothing but make calls
       (getppid, and stat, which takes the file system's mutex) dies
       cleanly, holding nothing. */
    for (int sig = SIGTERM, round = 0; round < 2; round++, sig = SIGKILL) {
        pid = fork();
        if (pid == 0) {
            for (;;) {
                getppid();
                struct stat st;
                stat("/bin/posixtest", &st);
            }
        }
        usleep(30000);
        kill(pid, sig);
        check(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == sig,
              sig == SIGTERM ? "SIGTERM ends a child busy in system calls" :
                               "SIGKILL ends a child busy in system calls");
    }
}

/* Copy-on-write: after fork both see the same values; a write is private. */
static char cow_page[3 * 4096] __attribute__((aligned(4096)));

static void test_cow(void) {
    printf("Copy-on-write:\n");
    memset(cow_page, 'p', sizeof(cow_page));
    int fds[2];
    pipe(fds);
    pid_t pid = fork();
    if (pid == 0) {
        struct vm_stats before, after;
        /* Write both first: if they lie on a stack page the child has not
           written yet, vmstat's copy-out would be a copy too. */
        memset(&after, 0, sizeof(after));
        memset(&before, 0, sizeof(before));
        vmstat(&before);
        bool same = cow_page[0] == 'p' && cow_page[8191] == 'p';
        cow_page[0] = 'c';                      /* one page copied */
        cow_page[1] = 'c';                      /* the same page: no second copy */
        vmstat(&after);
        char report[2] = { same ? 'y' : 'n', (char)('0' + (after.cow_copies - before.cow_copies)) };
        write(fds[1], report, 2);
        _exit(cow_page[0] == 'c' ? 0 : 1);
    }
    char report[2] = { 0 };
    read(fds[0], report, 2);
    close(fds[0]);
    close(fds[1]);
    int status;
    waitpid(pid, &status, 0);
    check(report[0] == 'y', "the child sees the parent's memory");
    check(report[1] == '1', "two writes to one page: one copy");
    if (report[1] != '1') printf("    (the child counted %c copies)\n", report[1]);
    check(WEXITSTATUS(status) == 0 && cow_page[0] == 'p', "the child's write is not seen by the parent");
    cow_page[4096] = 'q';                       /* our own again: no copy left to share */
    check(cow_page[4096] == 'q', "the parent writes its pages after the child ends");

    /* MAP_SHARED anonymous memory stays shared across fork. */
    int *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int *private = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    *shared = 1;
    *private = 1;
    pid = fork();
    if (pid == 0) {
        *shared = 42;
        *private = 42;
        _exit(0);
    }
    waitpid(pid, &status, 0);
    check(*shared == 42, "MAP_SHARED: the child's write is seen");
    check(*private == 1, "MAP_PRIVATE: it is not");
    munmap(shared, 4096);
    munmap(private, 4096);
}

static void test_exec(void) {
    printf("execve:\n");
    pid_t pid = fork();
    if (pid == 0) {
        char *argv[] = { "posixtest", "args", "A", "B", NULL };
        char *envp[] = { "POSIXTEST=yes", "OTHER=1", NULL };
        execve("/bin/posixtest", argv, envp);
        _exit(100);                             /* execve failed */
    }
    int status;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 33, "execve passes argv and envp (child exits 33)");
    check(execve("/no/such/program", NULL, NULL) < 0 && errno == ENOENT, "execve of a missing file: ENOENT");

    /* FD_CLOEXEC: the descriptor is gone in the new program. */
    int fds[2];
    check(pipe2(fds, O_CLOEXEC) == 0 && fcntl(fds[0], F_GETFD) == FD_CLOEXEC, "pipe2(O_CLOEXEC) sets FD_CLOEXEC");
    pid = fork();
    if (pid == 0) {
        char number[8];
        snprintf(number, sizeof(number), "%d", fds[0]);
        execl("/bin/posixtest", "posixtest", "closed", number, (char *)NULL);
        _exit(100);
    }
    waitpid(pid, &status, 0);
    check(WEXITSTATUS(status) == 0, "execve closes FD_CLOEXEC descriptors");
    close(fds[0]);
    close(fds[1]);
}

/* ---- Memory ---- */

static int write_readonly(void) {
    char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    p[0] = 1;
    mprotect(p, 4096, PROT_READ);
    p[0] = 2;                                   /* must fault */
    return 0;
}

static int read_none(void) {
    char *p = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p[0];                                /* must fault */
}

/* Recurse with a big frame until the 1 MiB stack runs out. */
static int deeper(int n) {
    volatile char frame[4096];
    frame[0] = (char)n;
    if (n < 0) return 0;                        /* never: keeps the compiler quiet */
    return deeper(n + 1) + frame[0];
}

static int overflow_stack(void) {
    return deeper(0);
}

static void test_memory(void) {
    printf("Memory:\n");
    char *p = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "mmap anonymous memory");
    p[0] = 'a';
    p[4096] = 'b';
    check(mprotect(p + 4096, 4096, PROT_READ) == 0 && p[4096] == 'b', "mprotect the middle page read-only");
    p[8192] = 'c';                              /* the other parts stay writable */
    check(mprotect(p + 4096, 4096, PROT_READ | PROT_WRITE) == 0, "and writable again");
    p[4096] = 'd';
    check(p[4096] == 'd', "it can be written again");
    check(WTERMSIG(in_child(write_readonly)) == SIGSEGV, "writing a PROT_READ page: SIGSEGV");
    check(WTERMSIG(in_child(read_none)) == SIGSEGV, "reading a PROT_NONE page: SIGSEGV");
    check(WTERMSIG(in_child(overflow_stack)) == SIGSEGV, "running off the stack: SIGSEGV (stack overflow)");
    check(munmap(p, 3 * 4096) == 0, "munmap");
    check(mprotect(p, 4096, PROT_READ) < 0 && errno == ENOMEM, "mprotect of unmapped memory: ENOMEM");
    check(mmap(NULL, 4096, PROT_READ, MAP_ANONYMOUS, -1, 0) == MAP_FAILED && errno == EINVAL,
          "mmap without SHARED or PRIVATE: EINVAL");
    check(mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, 99, 0) == MAP_FAILED && errno == EBADF,
          "mmap of a bad descriptor: EBADF");

    char *start = sbrk(0);
    check(sbrk(8192) == start && sbrk(0) == start + 8192, "sbrk grows the heap");
    start[8191] = 1;
    check(brk(start) == 0 && sbrk(0) == start, "brk shrinks it back");
    check(mlock(p, 4096) < 0 && errno == ENOMEM, "mlock of unmapped memory: ENOMEM");
}

/* ---- Signals ---- */

static volatile int got, last;

static void count_signal(int sig) {
    got++;
    last = sig;
}

static void segv_exit(int sig) {
    _exit(sig == SIGSEGV ? 42 : 1);
}

static int catch_segv(void) {
    signal(SIGSEGV, segv_exit);
    *(volatile int *)16 = 1;
    return 0;
}

static int wait_for_signal(void) {
    got = 0;                                    /* fork copied the parent's count */
    signal(SIGUSR1, count_signal);
    pause();
    return got == 1 ? 0 : 1;
}

static volatile uint64_t on_alt_stack;
static char alt_stack[16384];

static void where_am_i(int sig) {
    (void)sig;
    char here;
    on_alt_stack = (uint64_t)&here >= (uint64_t)alt_stack &&
                   (uint64_t)&here < (uint64_t)alt_stack + sizeof(alt_stack);
}

static void test_signals(void) {
    printf("Signals:\n");
    struct sigaction act = { count_signal, 0, 0 }, old;
    check(sigaction(SIGUSR1, &act, &old) == 0 && old.sa_handler == SIG_DFL, "sigaction installs a handler");
    got = 0;
    raise(SIGUSR1);
    check(got == 1 && last == SIGUSR1, "raise runs it");

    sigset_t set, pending;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, NULL);
    raise(SIGUSR1);
    check(got == 1, "a blocked signal waits");
    check(sigpending(&pending) == 0 && sigismember(&pending, SIGUSR1) == 1, "sigpending shows it");
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    check(got == 2, "unblocking delivers it");

    act.sa_flags = SA_RESETHAND;
    sigaction(SIGUSR2, &act, NULL);
    raise(SIGUSR2);
    sigaction(SIGUSR2, NULL, &old);
    check(got == 3 && old.sa_handler == SIG_DFL, "SA_RESETHAND: back to SIG_DFL after one");

    check(sigaction(SIGKILL, &act, NULL) < 0 && errno == EINVAL, "SIGKILL cannot be caught");
    check(kill(999999, SIGUSR1) < 0 && errno == ESRCH, "kill of no such process: ESRCH");
    check(kill(getpid(), 0) == 0, "kill with signal 0 checks it exists");

    int status = in_child(catch_segv);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 42, "a SIGSEGV handler runs on a crash");

    /* pause and a signal from the parent. */
    pid_t pid = fork();
    if (pid == 0) _exit(wait_for_signal());
    usleep(50000);
    kill(pid, SIGUSR1);
    check(waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 0, "pause returns after a handler");

    /* SIGSTOP, SIGCONT, and WUNTRACED / WCONTINUED. */
    pid = fork();
    if (pid == 0) {
        for (;;) sched_yield();
    }
    kill(pid, SIGSTOP);
    check(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP,
          "SIGSTOP: WIFSTOPPED");
    kill(pid, SIGCONT);
    check(waitpid(pid, &status, WCONTINUED) == pid && WIFCONTINUED(status), "SIGCONT: WIFCONTINUED");
    kill(pid, SIGTERM);
    check(waitpid(pid, &status, 0) == pid && WTERMSIG(status) == SIGTERM, "SIGTERM ends it");

    /* SIGCHLD comes when a child ends (and is ignored by default). */
    got = 0;
    signal(SIGCHLD, count_signal);
    pid = fork();
    if (pid == 0) _exit(0);
    waitpid(pid, &status, 0);
    check(got == 1 && last == SIGCHLD, "SIGCHLD when a child ends");
    signal(SIGCHLD, SIG_DFL);

    /* SIGPIPE: ignored, a write to a closed pipe says EPIPE. */
    int fds[2];
    pipe(fds);
    close(fds[0]);
    signal(SIGPIPE, SIG_IGN);
    check(write(fds[1], "x", 1) < 0 && errno == EPIPE, "write to a pipe with no reader: EPIPE");
    close(fds[1]);
    signal(SIGPIPE, SIG_DFL);

    /* alarm and sigsuspend. */
    got = 0;
    signal(SIGALRM, count_signal);
    sigemptyset(&set);
    sigaddset(&set, SIGALRM);
    sigprocmask(SIG_BLOCK, &set, NULL);
    alarm(1);
    sigset_t none;
    sigemptyset(&none);
    sigsuspend(&none);                          /* unblocked only while it waits */
    sigset_t now;
    sigprocmask(SIG_BLOCK, NULL, &now);
    check(got == 1 && last == SIGALRM, "alarm: SIGALRM comes, sigsuspend wakes");
    check(sigismember(&now, SIGALRM) == 1, "sigsuspend puts the mask back");
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    signal(SIGALRM, SIG_DFL);

    stack_t ss = { alt_stack, 0, sizeof(alt_stack) };
    check(sigaltstack(&ss, NULL) == 0, "sigaltstack");
    struct sigaction alt = { where_am_i, 0, SA_ONSTACK };
    sigaction(SIGUSR2, &alt, NULL);
    raise(SIGUSR2);
    check(on_alt_stack == 1, "SA_ONSTACK runs the handler there");
    signal(SIGUSR2, SIG_DFL);
}

/* ---- Files ---- */

static void test_files(void) {
    printf("Files and errno:\n");
    check(open("/no/such/file", O_RDONLY) < 0 && errno == ENOENT, "open of a missing file: ENOENT");
    check(read(77, NULL, 0) < 0 && errno == EBADF, "read of a bad descriptor: EBADF");
    check(open("/home", O_WRONLY) < 0 && errno == EISDIR, "opening a directory to write: EISDIR");
    int f = open("/home/ptx.txt", O_WRONLY | O_CREAT | O_EXCL, 0644);
    check(f >= 0, "O_CREAT | O_EXCL makes a file");
    check(open("/home/ptx.txt", O_WRONLY | O_CREAT | O_EXCL, 0644) < 0 && errno == EEXIST,
          "a second O_EXCL: EEXIST");
    write(f, "abc", 3);
    close(f);
    f = open("/home/ptx.txt", O_WRONLY | O_APPEND);
    lseek(f, 0, SEEK_SET);
    write(f, "def", 3);                         /* O_APPEND: at the end anyway */
    close(f);
    struct stat st;
    check(stat("/home/ptx.txt", &st) == 0 && st.st_size == 6 && S_ISREG(st.st_mode), "O_APPEND writes at the end");
    check(access("/home/ptx.txt", R_OK | W_OK) == 0, "access");
    check(symlink("/home/ptx.txt", "/home/ptx.lnk") == 0, "symlink");
    char target[64] = { 0 };
    check(readlink("/home/ptx.lnk", target, sizeof(target)) == 13 &&
          strcmp(target, "/home/ptx.txt") == 0, "readlink");
    check(lstat("/home/ptx.lnk", &st) == 0 && S_ISLNK(st.st_mode), "lstat sees the link");
    check(stat("/home/ptx.lnk", &st) == 0 && S_ISREG(st.st_mode), "stat follows it");
    check(link("/home/ptx.txt", "/home/ptx.two") == 0 && stat("/home/ptx.txt", &st) == 0 &&
          st.st_nlink == 2, "link: two names");
    check(rename("/home/ptx.two", "/home/ptx.lnk") == 0, "rename replaces an existing name");
    check(unlink("/home/ptx.lnk") == 0 && unlink("/home/ptx.txt") == 0, "unlink");
    check(mkdir("/home", 0755) < 0 && errno == EEXIST, "mkdir of an existing name: EEXIST");
    check(rmdir("/home") < 0 && errno == ENOTEMPTY, "rmdir of a full directory: ENOTEMPTY");
    mode_t old = umask(077);
    check(umask(old) == 077, "umask gives the old mask");
    check(lseek(0, 0, SEEK_CUR) < 0 && errno == ESPIPE, "lseek on the terminal: ESPIPE");
    int fl = fcntl(1, F_GETFL);
    check(fl >= 0 && (fl & O_ACCMODE) == O_WRONLY, "fcntl F_GETFL");
    int d = fcntl(1, F_DUPFD, 10);
    check(d >= 10, "fcntl F_DUPFD from 10");
    close(d);
}

/* ---- Many children ---- */

#define MANY 100

/* A process group of MANY children that wait, and one signal for all. */
static void test_many(void) {
    printf("Many children at once:\n");
    static pid_t child[MANY];
    int made = 0, status;
    for (; made < MANY; made++) {
        child[made] = fork();
        if (child[made] < 0) break;
        if (child[made] == 0) {
            setpgid(0, made ? child[0] : 0);
            for (;;) pause();
        }
        setpgid(child[made], child[0]);         /* both do it: whoever is first */
    }
    check(made == MANY, "fork makes 100, all running");
    check(waitpid(-1, &status, WNOHANG) == 0, "none has ended yet");
    check(made > 0 && kill(-child[0], SIGTERM) == 0, "one signal for their process group");
    bool each = true;
    for (int i = made - 1; i > 0; i -= 2) {     /* by number, the youngest first */
        each = each && waitpid(child[i], &status, 0) == child[i] && WTERMSIG(status) == SIGTERM;
        child[i] = 0;
    }
    int left = 0;
    for (pid_t pid; (pid = waitpid(-1, &status, 0)) > 0; left++) {
        bool ours = false;
        for (int i = 0; i < made; i++) {
            if (child[i] != pid) continue;
            child[i] = 0;
            ours = true;
        }
        each = each && ours && WTERMSIG(status) == SIGTERM;
    }
    check(each && left == made / 2, "it reaches all of them, and each is waited for once");
    check(errno == ECHILD, "then there are no more: ECHILD");
}

/* ---- Ids, time, the system ---- */

static int become_nobody(void) {
    if (setuid(1000) != 0 || getuid() != 1000 || geteuid() != 1000) return 1;
    if (setuid(0) == 0 || errno != EPERM) return 2;     /* no way back */
    if (reboot(RB_AUTOBOOT) == 0 || errno != EPERM) return 3;
    return 0;
}

static int new_session(void) {
    pid_t sid = setsid();
    return sid == getpid() && getsid(0) == sid && getpgid(0) == sid ? 0 : 1;
}

static void test_system(void) {
    printf("Ids, time and the system:\n");
    check(getuid() == 0 && geteuid() == 0 && getgid() == 0, "everyone starts as root");
    check(WEXITSTATUS(in_child(become_nobody)) == 0, "setuid(1000), and no way back to root");
    check(WEXITSTATUS(in_child(new_session)) == 0, "setsid in a child");
    check(setsid() < 0 && errno == EPERM, "setsid by a group leader: EPERM");

    struct timespec a, b, res;
    clock_gettime(CLOCK_MONOTONIC, &a);
    struct timespec nap = { 0, 30 * 1000000 };
    check(nanosleep(&nap, NULL) == 0, "nanosleep 30 ms");
    clock_gettime(CLOCK_MONOTONIC, &b);
    int64_t ns = (b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec);
    check(ns >= 29000000 && ns < 500000000, "CLOCK_MONOTONIC: about 30 ms went by");
    /* Short sleeps wake on time, not at the next 10 ms tick (best of 5:
       QEMU on a busy host can be late now and then). */
    int64_t best = -1;
    for (int i = 0; i < 5; i++) {
        struct timespec short_nap = { 0, 2 * 1000000 };
        clock_gettime(CLOCK_MONOTONIC, &a);
        nanosleep(&short_nap, NULL);
        clock_gettime(CLOCK_MONOTONIC, &b);
        int64_t took = (b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec);
        if (took < 2000000) { best = -1; break; }   /* short: wrong */
        if (best < 0 || took < best) best = took;
    }
    printf("  (2 ms sleep took %d us at best)\n", (int)(best / 1000));
    check(best >= 2000000 && best < 6000000, "nanosleep 2 ms: at least 2 ms, and not to the next tick");
    check(clock_getres(CLOCK_MONOTONIC, &res) == 0 && res.tv_nsec > 0, "clock_getres");
    struct timeval tv;
    check(gettimeofday(&tv, NULL) == 0 && tv.tv_sec > 1700000000, "gettimeofday: after 2023");
    check(time(NULL) >= tv.tv_sec, "time");
    struct timespec page, kernel;
    clock_gettime(CLOCK_REALTIME, &page);
    syscall(SYS_CLOCK_GETTIME, CLOCK_REALTIME, &kernel);
    long apart = (kernel.tv_sec - page.tv_sec) * 1000 + (kernel.tv_nsec - page.tv_nsec) / 1000000;
    check(page.tv_sec > 1000000000 && apart >= 0 && apart < 50,
          "CLOCK_REALTIME: the time page agrees with the kernel");
    check(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &a) == 0 && (a.tv_sec > 0 || a.tv_nsec > 0),
          "CLOCK_PROCESS_CPUTIME_ID counts our time");
    check(clock_gettime(99, &a) < 0 && errno == EINVAL, "an unknown clock: EINVAL");

    struct utsname u;
    check(uname(&u) == 0 && strcmp(u.sysname, "inos") == 0 && strcmp(u.machine, "x86_64") == 0, "uname");
    struct sysinfo info;
    check(sysinfo(&info) == 0 && info.totalram > info.freeram && info.procs > 0, "sysinfo");
    uint64_t r1 = 0, r2 = 0;
    check(getrandom(&r1, 8, 0) == 8 && getrandom(&r2, 8, 0) == 8 && r1 != r2, "getrandom");
    struct rlimit lim;
    check(getrlimit(RLIMIT_NOFILE, &lim) == 0 && lim.rlim_cur == 64, "getrlimit RLIMIT_NOFILE");
    check(setpriority(PRIO_PROCESS, 0, 3) == 0 && getpriority(PRIO_PROCESS, 0) == 3, "setpriority / getpriority");
    setpriority(PRIO_PROCESS, 0, 0);
    check(sched_yield() == 0, "sched_yield");
    char line[64];
    long waiting = -1;
    int fd = open("/posixtest-sync.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    write(fd, "text", 4);
    close(fd);
    sync();
    FILE *cache = fopen("/proc/cache", "r");
    while (cache && fgets(line, sizeof(line), cache)) sscanf(line, "dirty: %ld", &waiting);
    if (cache) fclose(cache);
    check(waiting == 0, "sync puts every change on the disk");
    unlink("/posixtest-sync.txt");

    struct syscall_stat stats[SYS_COUNT];
    check(syscall_stats(stats, SYS_COUNT) == SYS_COUNT && stats[SYS_FORK].calls > 0,
          "syscall_stats counts forks");
}

/* ---- Address space layout randomisation ---- */

/* Run "posixtest where" and read what it prints: where its code, heap,
   mmap memory and stack are. */
static bool where(char *out, size_t size) {
    int fds[2];
    if (pipe(fds) != 0) return false;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], 1);
        close(fds[0]);
        close(fds[1]);
        execl("/bin/posixtest", "posixtest", "where", (char *)NULL);
        _exit(1);
    }
    close(fds[1]);
    ssize_t n = 0, got;
    while (n < (ssize_t)size - 1 && (got = read(fds[0], out + n, size - 1 - (size_t)n)) > 0) n += got;
    out[n] = '\0';
    close(fds[0]);
    int status;
    waitpid(pid, &status, 0);
    return n > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void test_aslr(void) {
    printf("ASLR:\n");
    char a[128], b[128];
    check(where(a, sizeof(a)) && where(b, sizeof(b)), "a program reports its layout");
    /* code heap mmap stack: each must move (by chance the same: 1 in 16384 or less) */
    char *pa = a, *pb = b;
    const char *names[] = { "code (PIE)", "heap", "mmap", "stack" };
    for (int i = 0; i < 4; i++) {
        unsigned long x = strtoul(pa, &pa, 16), y = strtoul(pb, &pb, 16);
        char what[64];
        snprintf(what, sizeof(what), "two runs put the %s in different places", names[i]);
        check(x != 0 && y != 0 && x != y, what);
    }
}

/* ---- CPU affinity ---- */

/* Pinned to `cpu`: does every look over a while find us there? */
static bool stays_on(int cpu) {
    for (int i = 0; i < 200; i++) {
        if (sched_getcpu() != cpu) return false;
        if (i % 20 == 0) sched_yield();
    }
    return true;
}

static int child_affinity(void) {
    cpu_set_t set;
    return sched_getaffinity(0, sizeof(set), &set) == 0 && CPU_COUNT(&set) == 1 &&
           CPU_ISSET(1, &set) && stays_on(1) ? 0 : 1;
}

static void test_affinity(void) {
    printf("CPU affinity:\n");
    cpu_set_t all, set;
    check(sched_getaffinity(0, sizeof(all), &all) == 0 && CPU_ISSET(0, &all),
          "sched_getaffinity: CPU 0 is in it");
    int cpus = CPU_COUNT(&all);
    check(sched_getcpu() >= 0 && sched_getcpu() < 64, "sched_getcpu gives a CPU");
    CPU_ZERO(&set);
    CPU_SET(63, &set);
    check(sched_setaffinity(0, sizeof(set), &set) < 0 && errno == EINVAL,
          "no running CPU in the set: EINVAL");
    check(sched_setaffinity(99999, sizeof(all), &all) < 0 && errno == ESRCH, "no such process: ESRCH");
    if (cpus < 2) {
        printf("  (one CPU: skipping the moves)\n");
        return;
    }
    CPU_ZERO(&set);
    CPU_SET(1, &set);
    check(sched_setaffinity(0, sizeof(set), &set) == 0 && stays_on(1), "pinned to CPU 1, it runs there");
    check(WEXITSTATUS(in_child(child_affinity)) == 0, "a forked child keeps the affinity");
    CPU_ZERO(&set);
    CPU_SET(0, &set);
    check(sched_setaffinity(0, sizeof(set), &set) == 0 && stays_on(0), "moved to CPU 0, it runs there");
    check(sched_setaffinity(0, sizeof(all), &all) == 0, "back to every CPU");
}

/* ---- Shared memory and shared file mappings ---- */

/* poll: pipes say when they are ready, the time limit holds, a signal
   ends the wait. */
static long ms_between(const struct timespec *a, const struct timespec *b) {
    return (b->tv_sec - a->tv_sec) * 1000 + (b->tv_nsec - a->tv_nsec) / 1000000;
}

static void test_poll(void) {
    /* Who has waited for a program finds its files closed: not a little later. */
    bool closed = true;
    for (int i = 0; i < 50 && closed; i++) {
        int ends[2], status;
        char byte;
        if (pipe2(ends, O_NONBLOCK) < 0) break;
        pid_t child = fork();
        if (child == 0) _exit(0);
        close(ends[1]);
        closed = child > 0 && waitpid(child, &status, 0) == child && read(ends[0], &byte, 1) == 0;
        close(ends[0]);
    }
    check(closed, "a program's files are closed when waitpid returns");

    printf("poll:\n");
    int fds[2];
    pipe(fds);
    struct pollfd p[3] = { { fds[0], POLLIN, 0 }, { fds[1], POLLOUT, 0 }, { -1, POLLIN, 0 } };
    check(poll(p, 3, 0) == 1 && p[0].revents == 0 && p[1].revents == POLLOUT && p[2].revents == 0,
          "an empty pipe: writable, not readable");

    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    int n = poll(p, 1, 50);
    clock_gettime(CLOCK_MONOTONIC, &b);
    check(n == 0 && ms_between(&a, &b) >= 40, "nothing comes: 0 after the time limit");

    pid_t pid = fork();
    if (pid == 0) {
        usleep(30000);
        write(fds[1], "x", 1);
        _exit(0);
    }
    check(poll(p, 1, -1) == 1 && p[0].revents == POLLIN, "a write wakes a poll that waits for ever");
    char c;
    read(fds[0], &c, 1);
    int status;
    waitpid(pid, &status, 0);

    close(fds[1]);
    check(poll(p, 1, 1000) == 1 && (p[0].revents & POLLHUP), "the writer closed: POLLHUP");
    close(fds[0]);

    /* Many descriptors at once: each is looked at, not only the first four. */
    int many[8][2];
    struct pollfd all[8];
    for (int i = 0; i < 8; i++) {
        pipe(many[i]);
        all[i] = (struct pollfd){ many[i][1], POLLOUT, 0 };
    }
    int writable = poll(all, 8, 0);
    bool every = writable == 8;
    for (int i = 0; i < 8; i++) {
        every = every && all[i].revents == POLLOUT;
        close(many[i][0]);
        close(many[i][1]);
    }
    check(every, "eight pipes at once: all eight writable");

    struct pollfd bad = { 50, POLLIN, 0 };
    check(poll(&bad, 1, 0) == 1 && bad.revents == POLLNVAL, "a closed descriptor: POLLNVAL");

    /* A signal ends the wait. */
    pipe(fds);
    got = 0;
    signal(SIGUSR1, count_signal);
    pid = fork();
    if (pid == 0) {
        usleep(30000);
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    struct pollfd in = { fds[0], POLLIN, 0 };
    n = poll(&in, 1, 5000);
    check(n < 0 && errno == EINTR && got == 1, "a signal: EINTR, and the handler ran");
    waitpid(pid, &status, 0);
    signal(SIGUSR1, SIG_DFL);
    close(fds[0]);
    close(fds[1]);
}

static void test_shared(void) {
    printf("Shared memory:\n");
    shm_unlink("/posixtest");                   /* left over from an earlier run? */
    int fd = shm_open("/posixtest", O_RDWR | O_CREAT | O_EXCL, 0600);
    check(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC), "shm_open creates it (FD_CLOEXEC set)");
    check(shm_open("/posixtest", O_RDWR | O_CREAT | O_EXCL, 0600) < 0 && errno == EEXIST,
          "O_EXCL on an existing name: EEXIST");
    check(ftruncate(fd, 3 * 4096) == 0, "ftruncate sizes it");
    struct stat st;
    check(fstat(fd, &st) == 0 && st.st_size == 3 * 4096, "fstat gives the size");
    int *shared = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    check(shared != MAP_FAILED && shared[0] == 0, "mmap MAP_SHARED: zeroed");
    pid_t pid = fork();
    if (pid == 0) {
        shared[0] = 1234;                       /* the parent must see these */
        shared[2048] = 5678;
        _exit(0);
    }
    int status;
    waitpid(pid, &status, 0);
    check(shared[0] == 1234 && shared[2048] == 5678, "a child's writes are seen by the parent");

    /* Another program opens it by name. */
    int child = spawn_simple("posixtest", "shm");
    int code = -1;
    check(child > 0 && wait_code(child, &code) == child && code == 0 && shared[1] == 99,
          "another program opens it by name and writes");
    close(fd);
    check(shared[0] == 1234, "the mapping outlives the descriptor");
    check(shm_unlink("/posixtest") == 0, "shm_unlink");
    check(shm_open("/posixtest", O_RDWR, 0) < 0 && errno == ENOENT, "then the name is gone");
    check(shared[2048] == 5678, "but the memory stays while mapped");
    munmap(shared, 3 * 4096);
    check(shm_open("bad", O_RDWR | O_CREAT, 0600) < 0 && errno == EINVAL, "a name without '/': EINVAL");

    printf("Shared file mappings:\n");
    const char *path = "/posixtest-map.txt";
    int f = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    char text[6000];
    for (int i = 0; i < (int)sizeof(text); i++) text[i] = (char)('a' + i % 26);
    check(f >= 0 && write(f, text, sizeof(text)) == (ssize_t)sizeof(text), "a 6000-byte file");
    char *map = mmap(NULL, sizeof(text), PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
    check(map != MAP_FAILED && map[0] == 'a' && map[5999] == text[5999], "mmap MAP_SHARED shows it");
    map[1] = 'X';
    map[5000] = 'Y';
    check(msync(map, sizeof(text), MS_SYNC) == 0, "msync");
    char back[6000];
    lseek(f, 0, SEEK_SET);
    check(read(f, back, sizeof(back)) == (ssize_t)sizeof(back) && back[1] == 'X' && back[5000] == 'Y' &&
          back[2] == 'c', "read sees what was written through the mapping");
    pid = fork();
    if (pid == 0) {
        map[2] = 'Z';                           /* written back when the child ends */
        _exit(0);
    }
    waitpid(pid, &status, 0);
    check(map[2] == 'Z', "a child's write is seen in the parent's mapping");
    munmap(map, sizeof(text));
    lseek(f, 0, SEEK_SET);
    check(read(f, back, sizeof(back)) == (ssize_t)sizeof(back) && back[2] == 'Z' && back[1] == 'X',
          "and is in the file after munmap");
    struct stat fs;
    check(fstat(f, &fs) == 0 && fs.st_size == (off_t)sizeof(text), "the file keeps its size");
    int ro = open(path, O_RDONLY);
    check(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED && errno == EACCES,
          "MAP_SHARED + PROT_WRITE of a read-only descriptor: EACCES");
    close(ro);
    close(f);
    unlink(path);
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "where") == 0) {
        void *m = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        int local;
        printf("%lx %lx %lx %lx\n", (unsigned long)(uintptr_t)&main, (unsigned long)(uintptr_t)sbrk(0),
               (unsigned long)(uintptr_t)m, (unsigned long)(uintptr_t)&local);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "shm") == 0) {
        /* The shared memory test's other program. */
        int fd = shm_open("/posixtest", O_RDWR, 0);
        if (fd < 0) return 1;
        int *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED || p[0] != 1234) return 2;
        p[1] = 99;
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "args") == 0) {
        /* The execve test's child. */
        const char *value = getenv("POSIXTEST");
        bool ok = argc == 4 && strcmp(argv[2], "A") == 0 && strcmp(argv[3], "B") == 0 &&
                  value && strcmp(value, "yes") == 0 &&
                  environ[2] == NULL;
        return ok ? 33 : 1;
    }
    if (argc == 3 && strcmp(argv[1], "closed") == 0) {
        int fd = atoi(argv[2]);
        return fcntl(fd, F_GETFD) < 0 && errno == EBADF ? 0 : 1;
    }
    test_fork();
    test_many();
    test_cow();
    test_exec();
    test_memory();
    test_signals();
    test_files();
    test_poll();
    test_shared();
    test_aslr();
    test_affinity();
    test_system();
    printf("posixtest: %d failure%s\n", failures, failures == 1 ? "" : "s");
    return failures;
}
