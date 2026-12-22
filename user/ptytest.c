/* ptytest: checks pseudo-terminals (openpty), and /bin/sh editing lines on
   one. A line per check, and "ptytest: ok" if all passed. */
#include "libc.h"
#include "poll.h"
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
    type("cat /etc/desktop.m\t\r");
    check("Tab completes a file", shows("bounce"));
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
    test_ends();
    printf("ptytest: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
