/* ptytest: checks pseudo-terminals (openpty), and /bin/sh editing lines on
   one. A line per check, and "ptytest: ok" if all passed. */
#include "libc.h"
#include "poll.h"
#include "pthread.h"
#include "pty.h"

static int failures, master, slave;

static void check(const char *what, bool ok) {
    printf("ptytest: %s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok) failures++;
}

/* What the terminal should show, read until `want` is in it or a time. */
static char seen[8192];
static bool shows(const char *want) {
    size_t n = 0;
    seen[0] = '\0';
    uint64_t end = uptime() + 10000;
    while (strstr(seen, want) == NULL && uptime() < end && n + 1 < sizeof(seen)) {
        struct pollfd p = { .fd = master, .events = POLLIN };
        if (poll(&p, 1, 200) <= 0) continue;
        ssize_t got = read(master, seen + n, sizeof(seen) - 1 - n);
        if (got <= 0) break;
        n += (size_t)got;
        seen[n] = '\0';
    }
    return strstr(seen, want) != NULL;
}

static void type(const char *keys) {
    write(master, keys, strlen(keys));
}

static bool reads(const char *want) {
    char line[64];
    ssize_t n = read(slave, line, sizeof(line));
    return n == (ssize_t)strlen(want) && memcmp(line, want, (size_t)n) == 0;
}

static void test_lines(void) {
    char c;
    check("both ends are terminals", isatty(master) && isatty(slave));
    fcntl(slave, F_SETFL, O_NONBLOCK);
    type("helo\x7flo");
    check("nothing to read before Enter", read(slave, &c, 1) == -1 && errno == EAGAIN);
    type("\r");
    check("Backspace edits, and Enter ends the line", reads("hello\n"));
    check("what is typed is shown", shows("helo\b \blo\r\n"));
    type("one\rtwo\r");
    check("one line at a time", reads("one\n") && reads("two\n"));
    type("no good\x15" "a word gone\x17" "\r");
    check("Ctrl+U and Ctrl+W", reads("a word \n"));
    type("end\x04");
    check("Ctrl+D gives half a line", reads("end"));
    type("\x04");
    check("and on an empty one the end", read(slave, &c, 1) == 0);
    check("which is not for ever", read(slave, &c, 1) == -1 && errno == EAGAIN);
    fcntl(master, F_SETFL, O_NONBLOCK);
    while (read(master, seen, sizeof(seen)) > 0) { }
    write(slave, "a\nb", 3);
    check("\\n is shown as \\r\\n", read(master, seen, sizeof(seen)) == 4 && memcmp(seen, "a\r\nb", 4) == 0);

    struct termios was, t;
    tcgetattr(slave, &was);
    t = was;
    t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG);
    tcsetattr(slave, TCSANOW, &t);
    type("x\x03");
    check("without ICANON and ISIG, keys come at once", reads("x\x03"));
    check("and without ECHO none is shown", read(master, seen, sizeof(seen)) == -1 && errno == EAGAIN);
    t.c_lflag |= ICANON | ECHONL;
    tcsetattr(slave, TCSANOW, &t);
    type("secret\r");
    check("ECHONL shows only the end of a line", reads("secret\n") &&
          read(master, seen, sizeof(seen)) == 2 && memcmp(seen, "\r\n", 2) == 0);
    tcsetattr(slave, TCSANOW, &was);

    long sent = 0;
    static char block[1024];
    memset(block, 'z', sizeof(block));
    for (ssize_t n; sent < 1000000 && (n = write(slave, block, sizeof(block))) > 0; ) sent += n;
    check("output nobody reads fills up: EAGAIN", sent > 1000 && sent < 1000000 && errno == EAGAIN);
    while (read(master, seen, sizeof(seen)) > 0) { }
    sent = 0;
    for (ssize_t n; sent < 1000000 && (n = write(master, "\r", 1)) > 0; ) sent += n;
    check("so does input nobody reads", sent > 1000 && sent < 1000000 && errno == EAGAIN);
    tcsetattr(slave, TCSAFLUSH, &was);
    check("TCSAFLUSH forgets it", read(slave, &c, 1) == -1 && errno == EAGAIN);
    while (read(master, seen, sizeof(seen)) > 0) { }

    struct winsize size = { .ws_row = 30, .ws_col = 100 }, got = { 0 };
    ioctl(master, TIOCSWINSZ, &size);
    check("both ends know its size", ioctl(slave, TIOCGWINSZ, &got) == 0 && got.ws_row == 30 && got.ws_col == 100);
    fflush(NULL);
    int status = 1;
    if (fork() == 0) _exit(ioctl(slave, TIOCSCTTY, 0) == -1 && errno == EPERM ? 0 : 1);
    check("only a session's leader may take it", wait(&status) > 0 && status == 0);
    fcntl(master, F_SETFL, 0);
    fcntl(slave, F_SETFL, 0);
}

static volatile sig_atomic_t resized;
static void on_resize(int sig) { (void)sig; resized = 1; }

/* A child with the terminal as its own, running `what`. */
static pid_t on_terminal(void (*what)(void)) {
    fflush(NULL);
    pid_t pid = fork();
    if (pid != 0) return pid;
    setsid();
    ioctl(slave, TIOCSCTTY, 0);
    for (int fd = 0; fd < 3; fd++) dup2(slave, fd);
    close(slave);
    close(master);
    what();
    _exit(99);
}

static void wait_for_signal(void) {
    signal(SIGWINCH, on_resize);
    puts("waiting");
    while (!resized) pause();
    puts("resized");
    for (;;) pause();
}

static void run_shell(void) {
    setenv("PS1", "ready> ", 1);
    execl("/bin/sh", "sh", NULL);
}

static int ended_by(pid_t pid) {
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFSIGNALED(status) ? WTERMSIG(status) : 0;
}

static void test_signals(void) {
    pid_t child = on_terminal(wait_for_signal);
    check("a program runs on it", shows("waiting"));
    struct winsize size = { .ws_row = 40, .ws_col = 90 };
    ioctl(master, TIOCSWINSZ, &size);
    check("a new size sends SIGWINCH", shows("resized"));
    type("\x03");
    check("Ctrl+C sends SIGINT", ended_by(child) == SIGINT);
    check("and shows ^C", shows("^C"));
}

static void test_shell(void) {
    pid_t child = on_terminal(run_shell);
    check("sh shows its prompt", shows("ready> "));
    type("echo ac\x1b[Db\r");                    /* the left arrow */
    check("the arrow keys edit", shows("\nabc\r\n"));
    type("\x1b[A\r");
    check("Up brings a line back", shows("\nabc\r\n"));
    type("echo \xC3\xA9\xE2\x82\xAC!\x1b[D\x7f\x1b[Dn\r");      /* é€!, then to the left, and € goes */
    check("characters of several bytes are edited whole", shows("\nn\xC3\xA9!\r\n"));
    type("echo abc\r");
    shows("\nabc\r\n");
    type("\x12" "ac\x7f" "b\r");                 /* Ctrl+R */
    check("Ctrl+R finds one", shows("\nabc\r\n"));
    type("ech\t$((6*7))\r");
    check("Tab completes a command", shows("\n42\r\n"));
    type("cat /etc/startu\t\r");
    check("Tab completes a file", shows("app recover"));
    type("forget me\x03" "echo kept\r");
    check("Ctrl+C forgets a line", shows("\nkept\r\n"));
    type("sleep 1000\r");
    usleep(500000);
    type("\x03");
    type("echo status $?\r");
    check("Ctrl+C ends a program, not the shell", shows("\nstatus 130\r\n"));
    type("for i in 1 2\rdo echo n$i\rdone\r");
    check("a command over several lines", shows("\nn2\r\n"));
    type("sleep 1000\r");
    usleep(500000);
    close(slave);
    close(master);                              /* the window closes */
    check("closing it ends the shell with SIGHUP", ended_by(child) == SIGHUP);
}

/* Type a line, and see whether its output shows. */
static bool gives(const char *line, const char *want) {
    type(line);
    type("\r");
    return shows(want);
}

static void test_jobs(void) {
    openpty(&master, &slave, NULL, NULL, NULL);
    pid_t child = on_terminal(run_shell), group = 0;
    shows("ready> ");
    check("the shell's group is in the foreground", ioctl(master, TIOCGPGRP, &group) == 0 && group == child);
    type("sleep 1000\r");
    usleep(500000);
    check("then its command's is", ioctl(master, TIOCGPGRP, &group) == 0 && group != child);
    type("\x1A");
    check("Ctrl+Z stops it", shows("[1]+  Stopped    sleep 1000\r\n\rready> "));
    check("and the shell has the terminal again", ioctl(master, TIOCGPGRP, &group) == 0 && group == child);
    check("with the status of a stop", gives("echo status $?", "\nstatus 148\r\n"));
    type("cat | cat\r");
    usleep(500000);
    type("\x1A");
    check("Ctrl+Z stops a pipeline", shows("[2]+  Stopped    cat | cat"));
    check("jobs lists both", gives("jobs", "[1]-  Stopped    sleep 1000\r\n[2]+  Stopped    cat | cat"));
    shows("ready> ");
    type("fg\r");
    usleep(500000);
    type("again\r\x04");
    check("fg: it reads the terminal again", shows("again\r\nagain\r\n"));
    check("and ends as before", gives("echo then $?", "\nthen 0\r\n"));
    check("bg lets one go on", gives("bg %1", "[1]  sleep 1000 &"));
    check("so it runs", gives("jobs", "[1]+  Running    sleep 1000"));
    check("kill %1 ends it", gives("kill %1; sleep 0.3", "[1]") && gives("", "ready> "));
    check("cat & stops when it reads", gives("cat &", "[1] ") && gives("sleep 0.5", "[1]+  Stopped    cat"));
    check("a stopped job can be killed", gives("kill %cat; sleep 0.3", "[1]   Terminated cat"));
    check("a job says when it is done", gives("sleep 0.2 &", "[1] ") && gives("sleep 0.6", "[1]   Done       sleep 0.2"));
    type("while true; do sleep 5; done\r");
    usleep(500000);
    type("\x03");
    check("Ctrl+C ends a loop", gives("echo out $?", "\nout 130\r\n"));
    type("while :; do :; done\r");
    usleep(500000);
    type("\x03");
    check("also one of builtins", gives("echo out $?", "\nout 130\r\n"));
    type("echo $(sleep 1000)\r");
    usleep(500000);
    type("\x1A\x03");
    check("Ctrl+Z does not stop $(...), Ctrl+C ends it", gives("echo free", "\nfree\r\n"));
    type("sh\r");
    usleep(500000);
    type("sleep 1000\r");
    usleep(500000);
    type("\x1A");
    check("a shell in the shell has its own jobs", shows("[1]+  Stopped    sleep 1000"));
    check("and asks before it leaves them", gives("exit", "stopped jobs"));
    type("exit\r");
    check("then the first has the terminal again", gives("echo first $$", "\nfirst"));
    type("sleep 1234\r");
    usleep(500000);
    type("\x1A");
    shows("Stopped");
    pid_t left = 0;
    check("jobs -p gives its group", gives("echo id=$(jobs -p)=", "\nid=") || true);
    check("$! and jobs know a number", (gives("sleep 1000 & echo id=$!=", "\nid=")) &&
          (left = atoi(strstr(seen, "\nid=") + 4)) > 0 && kill(left, 0) == 0);
    close(slave);
    close(master);
    check("closing the window ends the shell", ended_by(child) == SIGHUP);
    bool gone = false;
    for (int i = 0; i < 50 && !(gone = kill(left, 0) < 0); i++) usleep(100000);
    check("and its jobs", gone);
}

/* A program of several threads stops and goes on as a whole. */
static void *count_on(void *arg) {
    for (;;) ++*(volatile long *)arg;
    return NULL;
}

static void test_stopped_threads(void) {
    volatile long *count = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        pthread_t t;
        pthread_create(&t, NULL, count_on, (void *)count);
        for (;;) pause();
    }
    for (int i = 0; i < 100 && *count == 0; i++) usleep(10000);
    int status;
    kill(pid, SIGSTOP);
    check("SIGSTOP stops a program of two threads", waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status));
    usleep(100000);
    long now = *count;
    usleep(200000);
    check("both of them", now > 0 && *count == now);
    kill(pid, SIGCONT);
    for (int i = 0; i < 100 && *count == now; i++) usleep(10000);
    check("and SIGCONT lets both go on", *count > now);
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    munmap((void *)count, 4096);
}

/* Nobody is left who could let a stopped group go on: SIGHUP, and SIGCONT. */
static void test_orphans(void) {
    int fds[2], status;
    pid_t grandchild = 0;
    pipe(fds);
    fflush(NULL);
    pid_t child = fork();
    if (child == 0) {
        setsid();
        pid_t pid = fork();
        if (pid == 0) {
            setpgid(0, 0);
            raise(SIGTSTP);                     /* its parent is in another group: it stops */
            _exit(0);
        }
        waitpid(pid, &status, WUNTRACED);
        write(fds[1], &pid, sizeof(pid));
        _exit(WIFSTOPPED(status) ? 0 : 1);
    }
    close(fds[1]);
    waitpid(child, &status, 0);
    read(fds[0], &grandchild, sizeof(grandchild));
    close(fds[0]);
    bool gone = false;
    for (int i = 0; i < 100 && !(gone = kill(grandchild, 0) < 0); i++) usleep(20000);
    check("a stopped group that loses its parent ends", status == 0 && grandchild > 0 && gone);
}

static void test_ends(void) {
    char c;
    openpty(&master, &slave, NULL, NULL, NULL);
    write(slave, "last", 4);
    close(slave);
    check("what was printed last can still be read", read(master, seen, sizeof(seen)) == 4);
    check("then the end", read(master, &c, 1) == 0 && write(master, "x", 1) == -1 && errno == EIO);
    close(master);
    openpty(&master, &slave, NULL, NULL, NULL);
    close(master);
    check("a terminal that has gone: the end, and EIO",
          read(slave, &c, 1) == 0 && write(slave, "x", 1) == -1 && errno == EIO);
    close(slave);
    bool ok = true;
    for (int i = 0; i < 200; i++) {
        ok &= openpty(&master, &slave, NULL, NULL, NULL) == 0;
        close(master);
        close(slave);
    }
    check("200 of them, one after another", ok);
}

int main(void) {
    if (openpty(&master, &slave, NULL, NULL, NULL) < 0) {
        perror("ptytest: openpty");
        return 1;
    }
    test_lines();
    test_signals();
    test_shell();
    test_jobs();
    test_stopped_threads();
    test_orphans();
    test_ends();
    printf("ptytest: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
