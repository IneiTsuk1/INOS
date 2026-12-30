/* debugtest: checks ptrace, the system call that debuggers use, and the
   debugger /bin/debug on programs of its own. Exits with the number of failures.
   "debugtest target" is a program to debug: it is only started by the test. */
#include <pthread.h>
#include "libc.h"
#include "pwd.h"
#include "sys/mman.h"
#include "sys/ptrace.h"
#include "sys/syscall.h"

static int failures;

static void check(const char *what, bool ok) {
    printf("  %-60s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

/* ---- What is debugged --------------------------------------------------------- */

static volatile int counter;

__attribute__((noinline)) int add_one(int x) {
    counter++;
    return x + 1;
}

static volatile int caught;
static void on_usr1(int sig) { caught += sig; }

static void *adds(void *arg) {
    for (int i = 0; i < 200; i++) add_one(i);
    (*(volatile int *)arg)++;
    return NULL;
}

/* ---- Helpers ------------------------------------------------------------------ */

static uint64_t u(const volatile void *p) { return (uint64_t)(uintptr_t)p; }

/* The next stop of `pid`: its event, or kind 0 with the wait status in .signal
   if it ended. */
static struct ptrace_event next_stop(pid_t pid) {
    struct ptrace_event e = { .size = sizeof(e) };
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return (struct ptrace_event){ .kind = -1 };
    }
    if (!WIFSTOPPED(status)) return (struct ptrace_event){ .signal = status };
    if (ptrace(PTRACE_EVENT, pid, 0, u(&e), 0) < 0) return (struct ptrace_event){ .kind = -2, .signal = errno };
    if (e.signal != WSTOPSIG(status)) e.kind = -3;
    return e;
}

/* A watched child waits for this to be closed before it does anything. */
static int gate = -1;
static void open_gate(void) {
    if (gate >= 0) close(gate);
    gate = -1;
}

static struct ptrace_event go(pid_t pid, int sig) {
    open_gate();
    if (ptrace(PTRACE_CONT, pid, 0, sig, 0) < 0) return (struct ptrace_event){ .kind = -4, .signal = errno };
    return next_stop(pid);
}

static struct ptrace_event step(pid_t thread, pid_t pid, int sig) {
    if (ptrace(PTRACE_SINGLESTEP, thread, 0, sig, 0) < 0) return (struct ptrace_event){ .kind = -4, .signal = errno };
    return next_stop(pid);
}

static struct ptrace_regs regs_of(pid_t thread) {
    struct ptrace_regs r = { .size = sizeof(r) };
    if (ptrace(PTRACE_GETREGS, thread, 0, u(&r), 0) < 0) r.rip = 0;
    return r;
}

static bool read_int(pid_t pid, const volatile int *at, int *value) {
    return ptrace(PTRACE_READ, pid, u(at), u(value), sizeof(*value)) == sizeof(*value);
}

/* A child that runs fn, watched by us and stopped before it. fork gives it our
   addresses, so the test knows where everything is. */
static pid_t watched_child(void (*fn)(void)) {
    int fds[2];
    if (pipe(fds) < 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        char c;
        close(fds[1]);
        read(fds[0], &c, 1);
        close(fds[0]);
        fn();
        _exit(0);
    }
    close(fds[0]);
    gate = fds[1];
    usleep(20000);                      /* until it waits in read */
    if (ptrace(PTRACE_ATTACH, pid, 0, 0, 0) < 0 || next_stop(pid).kind != PTRACE_EVENT_STOP) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        pid = -1;
    }
    return pid;
}

/* ---- ptrace --------------------------------------------------------------------- */

static void calls_three_times(void) {
    for (int i = 0; i < 3; i++) add_one(i);
    _exit(counter == 103 ? 7 : 8);
}

static void test_breakpoints(void) {
    printf("Breakpoints, steps, registers and memory:\n");
    counter = 100;
    pid_t pid = watched_child(calls_three_times);
    check("attach stops a program", pid > 0);
    if (pid < 0) return;
    struct ptrace_regs r = regs_of(pid);
    check("its registers say which call it is in", r.rip != 0 && r.call == SYS_READ);
    check("which cannot be changed then", ptrace(PTRACE_SETREGS, pid, 0, u(&r), 0) < 0 && errno == EBUSY);
    int value = 0;
    check("its memory can be read", read_int(pid, &counter, &value) && value == 100);
    uint8_t before = *(const uint8_t *)add_one, seen = 0;
    check("a breakpoint", ptrace(PTRACE_BREAK, pid, u(add_one), 0, 0) == 0);
    check("not twice", ptrace(PTRACE_BREAK, pid, u(add_one), 0, 0) < 0 && errno == EEXIST);
    check("nor at an address without memory", ptrace(PTRACE_BREAK, pid, 64, 0, 0) < 0 && errno == EFAULT);
    ptrace(PTRACE_READ, pid, u(add_one), u(&seen), 1);
    check("which the memory does not show", seen == before && *(const uint8_t *)add_one == before);
    struct ptrace_event e = go(pid, 0);
    r = regs_of(pid);
    check("the program stops there",
          e.kind == PTRACE_EVENT_BREAK && e.address == u(add_one) && r.rip == u(add_one) && r.rdi == 0 && r.call == -1);
    uint64_t before_sp = r.rsp;
    int steps = 0;
    do {
        e = step(pid, pid, 0);
        r = regs_of(pid);
    } while (e.kind == PTRACE_EVENT_STEP && r.rsp <= before_sp && ++steps < 100);
    check("single steps to the end of the function", e.kind == PTRACE_EVENT_STEP && steps > 1 && steps < 100 && r.rax == 1);
    check("which has run", read_int(pid, &counter, &value) && value == 101);
    e = go(pid, 0);
    r = regs_of(pid);
    check("the breakpoint is back for the second call", e.kind == PTRACE_EVENT_BREAK && r.rdi == 1);
    check("take it away", ptrace(PTRACE_UNBREAK, pid, u(add_one), 0, 0) == 0);
    value = 101;
    check("write its memory", ptrace(PTRACE_WRITE, pid, u(&counter), u(&value), 4) == 4);
    r.rdi = 41;
    check("change its registers", ptrace(PTRACE_SETREGS, pid, 0, u(&r), 0) == 0 && regs_of(pid).rdi == 41);
    e = go(pid, 0);
    check("it runs to its end, and waitpid tells",
          e.kind == 0 && WIFEXITED(e.signal) && WEXITSTATUS(e.signal) == 7);
    check("and is gone", ptrace(PTRACE_CONT, pid, 0, 0, 0) < 0 && errno == ESRCH);
}

static void takes_signals(void) {
    signal(SIGUSR1, on_usr1);
    kill(getpid(), SIGUSR1);
    kill(getpid(), SIGUSR1);
    if (caught != SIGUSR1) _exit(1);
    kill(getpid(), SIGTERM);            /* it has no handler: only the debugger can save it */
    *(volatile int *)16 = 1;            /* and this is no address */
    _exit(2);
}

static void test_signals(void) {
    printf("Signals and faults:\n");
    pid_t pid = watched_child(takes_signals);
    struct ptrace_event e = go(pid, 0);
    check("a signal is seen before it arrives", e.kind == PTRACE_EVENT_SIGNAL && e.signal == SIGUSR1);
    e = step(pid, pid, SIGUSR1);
    struct ptrace_regs r = regs_of(pid);
    check("passed on with a step: at the start of the handler",
          e.kind == PTRACE_EVENT_STEP && r.rip == u(on_usr1) && r.rdi == SIGUSR1);
    e = go(pid, 0);
    check("the next one", e.kind == PTRACE_EVENT_SIGNAL && e.signal == SIGUSR1);
    e = go(pid, 0);
    check("is kept from it", e.kind == PTRACE_EVENT_SIGNAL && e.signal == SIGTERM);
    e = go(pid, 0);
    check("and so is one that would end it",
          e.kind == PTRACE_EVENT_SIGNAL && e.signal == SIGSEGV && e.address == 16);
    int before = (int)regs_of(pid).rip;
    e = go(pid, 0);
    check("a fault comes again if nothing changed",
          e.signal == SIGSEGV && (int)regs_of(pid).rip == before);
    e = go(pid, SIGSEGV);
    check("and ends the program if it is passed on",
          e.kind == 0 && WIFSIGNALED(e.signal) && WTERMSIG(e.signal) == SIGSEGV);
}

static void waits_for_ever(void) {
    for (;;) pause();
}

static void spins(void) {
    for (;;) counter++;
}

static void test_control(void) {
    printf("Stopping, letting go, killing:\n");
    pid_t pid = watched_child(spins);
    open_gate();
    check("it goes on", ptrace(PTRACE_CONT, pid, 0, 0, 0) == 0);
    int a = 0, b = 0;
    check("a running program does not answer", ptrace(PTRACE_READ, pid, u(&counter), u(&a), 4) < 0 && errno == EBUSY);
    usleep(20000);
    check("interrupt stops it", ptrace(PTRACE_INTERRUPT, pid, 0, 0, 0) == 0 &&
          next_stop(pid).kind == PTRACE_EVENT_STOP);
    read_int(pid, &counter, &a);
    usleep(30000);
    read_int(pid, &counter, &b);
    check("and it stands still", a > 0 && a == b);
    ptrace(PTRACE_BREAK, pid, u(add_one), 0, 0);
    check("detach", ptrace(PTRACE_DETACH, pid, 0, 0, 0) == 0);
    check("then it is not ours", ptrace(PTRACE_INTERRUPT, pid, 0, 0, 0) < 0 && errno == ESRCH);
    usleep(20000);
    check("attach again", ptrace(PTRACE_ATTACH, pid, 0, 0, 0) == 0 && next_stop(pid).kind == PTRACE_EVENT_STOP);
    read_int(pid, &counter, &a);
    check("it ran on meanwhile", a != b);
    check("nobody else may", ptrace(PTRACE_ATTACH, pid, 0, 0, 0) < 0 && errno == EPERM);
    kill(pid, SIGKILL);
    struct ptrace_event e = next_stop(pid);
    check("a kill ends it while it is stopped", e.kind == 0 && WTERMSIG(e.signal) == SIGKILL);

    /* A program that is not our child: a child of our child. */
    int fds[2];
    pipe(fds);
    pid_t parent = fork();
    if (parent == 0) {
        pid_t child = fork();
        if (child == 0) waits_for_ever();
        write(fds[1], &child, sizeof(child));
        int status = 0;
        while (waitpid(child, &status, 0) < 0) { }
        _exit(WIFSIGNALED(status) ? WTERMSIG(status) : 99);
    }
    pid_t other = 0;
    read(fds[0], &other, sizeof(other));
    close(fds[0]);
    close(fds[1]);
    check("attach to somebody else's child",
          ptrace(PTRACE_ATTACH, other, 0, 0, 0) == 0 && next_stop(other).kind == PTRACE_EVENT_STOP);
    ptrace(PTRACE_CONT, other, 0, 0, 0);
    kill(other, SIGTERM);
    e = next_stop(other);
    check("its signals come to us", e.kind == PTRACE_EVENT_SIGNAL && e.signal == SIGTERM);
    e = go(other, SIGTERM);
    check("and its end", e.kind == 0 && WTERMSIG(e.signal) == SIGTERM);
    int status = 0;
    check("which its parent hears of too", waitpid(parent, &status, 0) == parent && WEXITSTATUS(status) == SIGTERM);
}

static void with_threads(void) {
    pthread_t t[3];
    static volatile int done;
    counter = 0;
    for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, adds, (void *)&done);
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    _exit(done == 3 ? 5 : 6);
}

static void test_threads(void) {
    printf("Threads:\n");
    pid_t pid = watched_child(with_threads);
    ptrace(PTRACE_BREAK, pid, u(add_one), 0, 0);
    int hits = 0, others = 0, most = 0, bad = 0;
    struct ptrace_event e = go(pid, 0);
    while (e.kind == PTRACE_EVENT_BREAK) {
        hits++;
        if (e.thread != pid) others++;
        if (regs_of(e.thread).rip != u(add_one)) bad++;
        int ids[8];
        int n = (int)ptrace(PTRACE_THREADS, pid, 0, u(ids), 8);
        if (n > most) most = n;
        e = step(e.thread, pid, 0);
        if (e.kind != PTRACE_EVENT_STEP) break;
        e = go(pid, 0);
    }
    check("each call of each thread stops at the breakpoint", hits == 600 && others == 600 && bad == 0);
    check("all the threads are listed", most == 4);
    check("and the program ends well", e.kind == 0 && WEXITSTATUS(e.signal) == 5);
}

static void forks(void) {
    pid_t child = fork();
    if (child == 0) _exit(add_one(3) == 4 ? 4 : 0);
    int status = 0;
    waitpid(child, &status, 0);
    add_one(1);
    _exit(WIFEXITED(status) ? WEXITSTATUS(status) : 9);
}

static void test_fork(void) {
    printf("Children, new programs, and a debugger that ends:\n");
    pid_t pid = watched_child(forks);
    ptrace(PTRACE_BREAK, pid, u(add_one), 0, 0);
    struct ptrace_event e = go(pid, 0);
    check("a breakpoint in a program that forks stops only it", e.kind == PTRACE_EVENT_BREAK && e.thread == pid);
    e = go(pid, 0);
    /* We are at the breakpoint still: a CONT alone hits it again. */
    check("and again without a step", e.kind == PTRACE_EVENT_BREAK);
    step(pid, pid, 0);
    e = go(pid, 0);
    check("its child did not have it", e.kind == 0 && WEXITSTATUS(e.signal) == 4);

    pid = fork();
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0, 0);
        execl("/bin/true", "true", NULL);
        _exit(9);
    }
    e = next_stop(pid);
    check("traceme: it stops at its execve", e.kind == PTRACE_EVENT_EXEC && regs_of(pid).rip != 0);
    struct ptrace_map m = { .size = sizeof(m) };
    uint64_t at = 0;
    bool program = false, stack = false;
    while (ptrace(PTRACE_MAP, pid, at, u(&m), 0) == 0) {
        if (strcmp(m.name, "/bin/true") == 0 && (m.prot & PROT_EXEC)) program = regs_of(pid).rip >= m.start && regs_of(pid).rip < m.end;
        if (strcmp(m.name, "[stack]") == 0) stack = regs_of(pid).rsp >= m.start && regs_of(pid).rsp < m.end;
        at = m.end;
    }
    check("its memory map names the program and the stack", program && stack && errno == ENOENT);
    e = go(pid, 0);
    check("and it runs", e.kind == 0 && WIFEXITED(e.signal) && WEXITSTATUS(e.signal) == 0);

    /* A debugger that is killed: what it started ends, what it attached to
       goes on without its breakpoints. */
    int *seen = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pid_t runner = fork();
    if (runner == 0) for (;;) { add_one(1); seen[0]++; usleep(1000); }
    pid_t debugger = fork();
    if (debugger == 0) {
        pid_t own = fork();
        if (own == 0) {
            ptrace(PTRACE_TRACEME, 0, 0, 0, 0);
            execl("/bin/sleep", "sleep", "1000", NULL);
            _exit(9);
        }
        seen[1] = own;
        next_stop(own);
        ptrace(PTRACE_CONT, own, 0, 0, 0);
        ptrace(PTRACE_ATTACH, runner, 0, 0, 0);
        next_stop(runner);
        ptrace(PTRACE_BREAK, runner, u(add_one), 0, 0);
        seen[2] = go(runner, 0).kind;
        for (;;) pause();
    }
    while (seen[2] == 0) usleep(1000);
    int count = seen[0];
    check("a debugger stopped it at a breakpoint", seen[2] == PTRACE_EVENT_BREAK);
    kill(debugger, SIGKILL);
    waitpid(debugger, NULL, 0);
    for (int i = 0; i < 2000 && seen[0] < count + 5; i++) usleep(1000);
    check("that debugger is killed: the program goes on", seen[0] >= count + 5);
    bool gone = false;
    for (int i = 0; i < 2000 && !gone; i++) {
        gone = kill(seen[1], 0) < 0 && errno == ESRCH;
        usleep(1000);
    }
    check("and the one that it started ends", gone);
    kill(runner, SIGKILL);
    waitpid(runner, NULL, 0);
}

static void test_rights(void) {
    printf("Who may:\n");
    if (getuid() != 0) return;
    pid_t victim = fork();
    if (victim == 0) waits_for_ever();
    pid_t pid = fork();
    if (pid == 0) {
        if (setgid(1000) || setuid(1000)) _exit(2);
        _exit(ptrace(PTRACE_ATTACH, victim, 0, 0, 0) < 0 && errno == EPERM ? 0 : 1);
    }
    int status = 1;
    waitpid(pid, &status, 0);
    check("not another user's program", status == 0);
    pid = fork();
    if (pid == 0) {
        syscall(SYS_DENY, DENY_NETWORK, 0);
        _exit(ptrace(PTRACE_ATTACH, victim, 0, 0, 0) < 0 && errno == EPERM ? 0 : 1);
    }
    waitpid(pid, &status, 0);
    check("nor one with rights that we gave up", status == 0);
    kill(victim, SIGKILL);
    waitpid(victim, NULL, 0);
    /* su is set-user-id root: under a user's debugger it stays that user's. */
    pid = fork();
    if (pid == 0) {
        if (setgid(1000) || setuid(1000)) _exit(2);
        pid_t su = fork();
        if (su == 0) {
            ptrace(PTRACE_TRACEME, 0, 0, 0, 0);
            execl("/bin/su", "su", NULL);
            _exit(9);
        }
        bool stopped = next_stop(su).kind == PTRACE_EVENT_EXEC;
        char line[128];
        uint32_t uid = 0, caps = 1;
        int id;
        FILE *f = fopen("/proc/caps", "r");
        while (f && fgets(line, sizeof(line), f)) {
            uint32_t of_user, has;
            if (sscanf(line, "%d %u %x", &id, &of_user, &has) == 3 && id == su) { uid = of_user; caps = has; }
        }
        _exit(stopped && uid == 1000 && caps == 0 ? 0 : 1);
    }
    waitpid(pid, &status, 0);
    check("a set-user-id program gets no rights under a debugger", status == 0);
    check("init is not to be watched", ptrace(PTRACE_ATTACH, 1, 0, 0, 0) < 0);
}

/* ---- /bin/debug --------------------------------------------------------------------- */

struct pair { int a, b; };
volatile struct pair pair = { 3, 4 };
char greeting[] = "good day";
const char *volatile greets = greeting;

__attribute__((noinline)) static int inner(int x) {
    pair.a += x;                                /* "inner: first line" */
    counter = pair.a;                           /* "inner: second line" */
    return counter * 2;
}

__attribute__((noinline)) static int outer(int x) {
    int y = inner(x);
    return y + add_one(x);                      /* "outer: second line" */
}

/* "debugtest target": what the debugger is tried on. */
static int target_main(int argc, char **argv) {
    if (argc > 2 && strcmp(argv[2], "spin") == 0) spins();
    if (argc > 2 && strcmp(argv[2], "crash") == 0) *(volatile int *)24 = inner(1);
    int got = outer(5);
    printf("target: %d %s\n", got, greets);
    return got == 22 ? 0 : 1;
}

static char output[8192];

/* Run debug with these arguments and give what it and its program print. After
   `ms`, if that is not 0, Ctrl+C comes. */
static const char *debug(const char *commands, const char *mode, int ms) {
    int fds[2];
    pipe(fds);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        int null = open("/dev/null", O_RDONLY);
        dup2(null, 0);
        dup2(fds[1], 1);
        dup2(fds[1], 2);
        close(fds[0]);
        close(fds[1]);
        execl("/bin/debug", "debug", "-c", commands, "/bin/debugtest", "target", mode, NULL);
        _exit(9);
    }
    close(fds[1]);
    if (ms) {
        usleep((unsigned)ms * 1000);
        kill(-pid, SIGINT);
    }
    size_t n = 0;
    ssize_t got;
    while ((got = read(fds[0], output + n, sizeof(output) - 1 - n)) > 0) n += (size_t)got;
    output[n] = '\0';
    close(fds[0]);
    waitpid(pid, NULL, 0);
    return output;
}

/* Are all of these in `text`, in this order? */
static bool in_order(const char *text, const char *const *words) {
    for (; *words; words++) {
        text = strstr(text, *words);
        if (text == NULL) {
            printf("    not there: %s\n%s\n", *words, output);
            return false;
        }
        text += strlen(*words);
    }
    return true;
}
#define SAYS(commands, mode, ms, ...) in_order(debug(commands, mode, ms), (const char *const[]){ __VA_ARGS__, NULL })

static void test_debugger(void) {
    printf("The debugger:\n");
    check("a program runs in it", SAYS("continue", "", 0, "/bin/debugtest", "_start", "target: 22 good day",
                                       "ended with 0"));
    check("break at a function, and who called it",
          SAYS("break inner; continue; bt; print $rdi", "", 0, "Breakpoint 1, inner", "(user/tests/debugtest.c:", "#0", "inner",
               "#1", "outer", "#2", "main", "__libc_start", "$rdi = 5"));
    check("next goes over a line, step into a call, finish out of it",
          SAYS("break outer; c; step; next; x pair 8; finish; next; info b", "", 0, "Breakpoint 1, outer", "inner",
               "inner", "08 00 00 00 04 00 00 00", "It gives 16", "outer", "outer", "hit 1 times"));
    check("print and set variables and registers",
          SAYS("break add_one; c; p counter; set counter = 70; set $rax = 1; p $rax; string greets; stepi; delete; c", "", 0,
               "counter = 8", "$rax = 1", "\"good day\"", "add_one", "ended with"));
    check("a crash: where it was",
          SAYS("c; bt; info registers; c", "crash", 0, "Signal 11", "for address 0x18", "main", "rip",
               "ended by signal 11"));
    check("Ctrl+C stops it, and it can go on",
          SAYS("c; info threads; break spins; p counter; kill", "spin", 500, "Signal 2", "spins", "counter = "));
    check("run starts it again, with the same breakpoints",
          SAYS("tbreak outer; break inner; run; c; c; info maps; kill", "", 0, "Breakpoint 1, outer", "Breakpoint 2, inner",
               "r-x /bin/debugtest", "[stack]"));
    check("what it does not know, it says",
          SAYS("break nothing; print nothing; break debugtest.c:99999; what; thread 1", "", 0, "no function \"nothing\"",
               "nothing named \"nothing\"", "no code at", "no command", "no thread"));
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "target") == 0) return target_main(argc, argv);
    printf("debugtest: ptrace and /bin/debug\n");
    test_breakpoints();
    test_signals();
    test_control();
    test_threads();
    test_fork();
    test_rights();
    test_debugger();
    printf(failures ? "debugtest: %d FAILED\n" : "debugtest: all ok\n", failures);
    return failures;
}
