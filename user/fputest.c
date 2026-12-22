/* fputest: floating point in programs (item 66). The kernel gives each
   thread its own x87/SSE registers: threads computing at once get the
   same answers as one alone, a signal handler that uses the FPU leaves the
   interrupted code's registers alone, fork copies them, execve resets
   them, and an unmasked floating-point error is SIGFPE. Exits with the
   number of failures. */
#include "libc.h"

#define THREADS 4
#define STEPS   200000

static int failures;

static void check(bool ok, const char *what) {
    printf("  %-52s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

static uint32_t get_mxcsr(void) {
    uint32_t v;
    __asm__ volatile ("stmxcsr %0" : "=m"(v));
    return v;
}

static void set_mxcsr(uint32_t v) {
    __asm__ volatile ("ldmxcsr %0" : : "m"(v));
}

/* A sum whose bits depend on every step: any lost register shows. */
static double series(int seed) {
    double x = seed + 0.5, sum = 0;
    for (int i = 1; i <= STEPS; i++) {
        x = x * 1.0000001 + 1.0 / i;
        sum += x / (i + seed);
        if ((i & 4095) == 0) sched_yield();     /* switch while registers are live */
    }
    return sum;
}

static void *thread_series(void *arg) {
    double *out = arg;
    *out = series((int)out[1]);
    return NULL;
}

/* A handler that uses xmm0-xmm15 and changes the rounding mode. */
static volatile int handled;
static void use_fpu(int sig) {
    (void)sig;
    set_mxcsr(0x7F80);                          /* round toward zero */
    __asm__ volatile ("pcmpeqd %%xmm0, %%xmm0; movdqa %%xmm0, %%xmm8; movdqa %%xmm0, %%xmm15"
                      ::: "xmm0", "xmm8", "xmm15");
    handled++;
}

/* Keep a pattern in xmm0 and xmm8 while signals arrive; true if it
   never changed. */
static bool registers_kept(long rounds) {
    long bad;
    __asm__ volatile (
        "mov $0x1234567890abcdef, %%rax\n"
        "movq %%rax, %%xmm0\n"
        "movq %%rax, %%xmm8\n"
        "xor %0, %0\n"
        "1: movq %%xmm0, %%rcx\n"
        "cmp %%rax, %%rcx\n"
        "jne 2f\n"
        "movq %%xmm8, %%rcx\n"
        "cmp %%rax, %%rcx\n"
        "jne 2f\n"
        "dec %1\n"
        "jnz 1b\n"
        "jmp 3f\n"
        "2: mov $1, %0\n"
        "3:\n"
        : "=&r"(bad), "+r"(rounds) : : "rax", "rcx", "xmm0", "xmm8", "cc");
    return bad == 0;
}

static pid_t parent;
static volatile bool sending;
static void *send_signals(void *arg) {
    (void)arg;
    sigset_t usr1 = 1ull << (SIGUSR1 - 1);
    sigprocmask(SIG_BLOCK, &usr1, NULL);        /* so they go to the main thread */
    for (int i = 0; i < 100000 && handled < 50; i++) {
        kill(parent, SIGUSR1);
        sched_yield();
    }
    sending = false;
    return NULL;
}

static int child_status(pid_t pid) {
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) return -1;
    return status;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "mxcsr") == 0) return get_mxcsr() == 0x1F80 ? 0 : 1;
    printf("fputest: floating point in programs\n");

    /* Threads at once get what one thread alone gets, to the bit. */
    double alone[THREADS], together[THREADS][2];
    for (int i = 0; i < THREADS; i++) alone[i] = series(i);
    pthread_t threads[THREADS];
    for (int i = 0; i < THREADS; i++) {
        together[i][1] = i;
        pthread_create(&threads[i], NULL, thread_series, together[i]);
    }
    double mine = series(7), mine_alone = series(7);
    bool same = mine == mine_alone;
    for (int i = 0; i < THREADS; i++) {
        pthread_join(threads[i], NULL);
        same &= together[i][0] == alone[i];
    }
    check(same, "threads computing at once agree with one alone");
    check((long)(alone[1] * 1000) > 0, "and get a sensible answer");

    /* A handler's floating point does not leak into the code it interrupted. */
    signal(SIGUSR1, use_fpu);
    set_mxcsr(0x1F80);
    parent = getpid();
    pthread_t sender;
    sending = true;
    pthread_create(&sender, NULL, send_signals, NULL);
    bool kept = true;
    while (sending && kept) kept = registers_kept(200000);
    pthread_join(sender, NULL);
    check(handled >= 50 && kept, "a signal handler leaves xmm registers alone");
    check(get_mxcsr() == 0x1F80, "and the rounding mode");

    /* fork copies the state; execve starts clean. */
    set_mxcsr(0x3F80);                          /* round down */
    pid_t pid = fork();
    if (pid == 0) _exit(get_mxcsr() == 0x3F80 ? 0 : 1);
    int status = child_status(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "fork copies the FPU state");
    pid = fork();
    if (pid == 0) {
        char *args[] = { "/bin/fputest", "mxcsr", NULL };
        execv(args[0], args);
        _exit(2);
    }
    status = child_status(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "execve starts with a clean one");
    set_mxcsr(0x1F80);

    /* Unmasked errors are SIGFPE: SSE (#XM) and x87 (#MF). */
    pid = fork();
    if (pid == 0) {
        set_mxcsr(0x1F80 & ~(1u << 9));         /* divide by zero unmasked */
        volatile double zero = 0, one = 1;
        volatile double r = one / zero;
        (void)r;
        _exit(get_mxcsr() & 0x3F);              /* no trap: the flags it raised */
    }
    status = child_status(pid);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 4)
        printf("  (an SSE divide by zero set the flag but did not trap: QEMU's\n"
               "   emulator has no #XM; real CPUs and KVM give SIGFPE)\n");
    else
        check(WIFSIGNALED(status) && WTERMSIG(status) == SIGFPE, "an SSE divide by zero is SIGFPE");
    pid = fork();
    if (pid == 0) {
        uint16_t cw = 0x037F & ~(1u << 2);      /* x87: divide by zero unmasked */
        __asm__ volatile ("fninit; fldcw %0; fld1; fldz; fdivrp; fwait" : : "m"(cw));
        _exit(0);
    }
    status = child_status(pid);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGFPE, "an x87 divide by zero is SIGFPE");

    printf("fputest: %d failure%s\n", failures, failures == 1 ? "" : "s");
    return failures;
}
