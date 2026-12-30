/* sigtest: checks signals. A handler runs and the program carries on
   where it was; a handler interrupts a blocking read; the default action
   ends a program (exit code 128 + the signal); SIG_IGN ignores. Exits with the
   number of failures. "sigtest wait" is the child it uses, and
   "sigtest catch" waits for Ctrl+C, counting the presses. */
#include "libc.h"

static int failures;
static volatile int caught, last_signal;

static void check(bool ok, const char *what) {
    printf("  %-48s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

static void handler(int sig) {
    caught++;
    last_signal = sig;
}

/* Registers must survive a handler: compute with many live values around one. */
static __attribute__((noinline)) uint64_t busy_sum(int id) {
    uint64_t a = 1, b = 2, c = 3, d = 4, e = 5, f = 6, g = 7, h = 8;
    for (int i = 0; i < 2000000; i++) {
        a += b ^ i; b += c; c += d ^ a; d += e; e += f ^ c; f += g; g += h ^ e; h += a;
        if (i == 1000000) kill(id, SIGUSR2);      /* lands in the middle of the loop */
    }
    return a ^ b ^ c ^ d ^ e ^ f ^ g ^ h;
}

int main(void) {
    char arguments[16];
    args(arguments, sizeof(arguments));
    if (strcmp(arguments, "wait") == 0) {
        /* Block in a read that never ends, until a signal interrupts it. */
        struct sigaction act = { .sa_handler = handler };       /* (signal would let it start again) */
        sigaction(SIGUSR1, &act, NULL);
        int fds[2];
        pipe(fds);
        char c;
        int64_t n = read(fds[0], &c, 1);
        return n < 0 && caught == 1 ? 42 : 1;
    }
    if (strcmp(arguments, "catch") == 0) {
        signal(SIGINT, handler);
        printf("Press Ctrl+C three times (a fourth would kill me).\n");
        while (caught < 3) usleep(10 * 1000);
        printf("Caught SIGINT %d times.\n", caught);
        return 0;
    }

    printf("Signals:\n");
    int me = getpid();
    check(signal(SIGUSR1, handler) == SIG_DFL_HANDLER, "install a handler");
    kill(me, SIGUSR1);
    check(caught == 1 && last_signal == SIGUSR1, "it runs on kill(getpid(), SIGUSR1)");

    signal(SIGUSR2, handler);
    uint64_t want = 0;
    {
        signal_handler old = signal(SIGUSR2, SIG_IGN_HANDLER);
        want = busy_sum(me);                      /* ignored: the plain result */
        signal(SIGUSR2, old);
    }
    caught = 0;
    uint64_t got = busy_sum(me);
    check(caught == 1 && got == want, "registers survive a handler");

    signal(SIGUSR1, SIG_IGN_HANDLER);
    caught = 0;
    kill(me, SIGUSR1);
    check(caught == 0, "SIG_IGN ignores it");

    /* A child blocked in a pipe read: the signal ends the read early. */
    int id = spawn_simple("sigtest", "wait");
    usleep(50 * 1000);
    kill(id, SIGUSR1);
    int code = -1;
    check(wait_code(id, &code) == id && code == 42, "a signal interrupts a blocked read");

    /* A sleep: the handler ends it, and it says what was left. */
    struct timespec nap = { 5, 0 }, left = { 0, 0 };
    signal(SIGALRM, handler);
    alarm(1);
    check(nanosleep(&nap, &left) < 0 && errno == EINTR && left.tv_sec >= 3 && left.tv_sec < 5,
          "a handler ends a sleep, which says how long was left");
    /* But being stopped does not: it lasts as long as was asked. */
    id = spawn_simple("sleep", "0.5");
    uint64_t from = uptime();
    usleep(100 * 1000);
    kill(id, SIGSTOP);
    int stopped = 0;
    waitpid(id, &stopped, WUNTRACED);
    kill(id, SIGCONT);
    check(WIFSTOPPED(stopped) && wait_code(id, &code) == id && code == 0 && uptime() - from >= 490 &&
          uptime() - from < 4000, "a stopped sleep goes on, and ends on time");

    /* The default action ends the program, even a busy one. */
    id = spawn_simple("spin", "");
    usleep(50 * 1000);
    check(kill(id, SIGTERM) == 0, "kill a spinning child with SIGTERM");
    check(wait_code(id, &code) == id && code == 128 + SIGTERM, "it ended, with code 143 (SIGTERM)");
    id = spawn_simple("sigtest", "wait");          /* blocked, with no handler for this one */
    usleep(50 * 1000);
    kill(id, SIGINT);
    check(wait_code(id, &code) == id && code == 130, "SIGINT ends a blocked child");
    check(kill(id, SIGINT) < 0, "kill of a program that has ended fails");

    printf("sigtest: %d failure%s\n", failures, failures == 1 ? "" : "s");
    return failures;
}
