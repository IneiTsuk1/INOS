/* fputest: floating point in programs (item 66). The kernel gives each
   thread its own x87/SSE registers: threads computing at once get the
   same answers as one alone, a signal handler that uses the FPU leaves the
   interrupted code's registers alone, fork copies them, execve resets
   them (AVX's ymm registers too, on a CPU that has them), and an unmasked floating-point error is SIGFPE. Exits with the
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
static volatile int handled;                    /* how often the handler under test ran */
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
/* Until 50 have come. Another CPU may see a signal only at its next tick, so this
   takes a while, however fast we send. */
static void *send_signals(void *arg) {
    (void)arg;
    sigset_t usr1 = 1ull << (SIGUSR1 - 1);
    sigprocmask(SIG_BLOCK, &usr1, NULL);        /* so they go to the main thread */
    for (uint64_t end = uptime() + 20000; handled < 50 && uptime() < end; ) {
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

/* ---- AVX: ymm0-ymm15, whose upper halves only XSAVE saves -------------- */

typedef unsigned char ymm_file[16][32] __attribute__((aligned(32)));

#define EACH_YMM(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) \
                    X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15)
#define LOAD_YMM(n)  "vmovdqu " #n "*32(%[in]), %%ymm" #n "\n"
#define STORE_YMM(n) "vmovdqu %%ymm" #n ", " #n "*32(%[out])\n"
#define YMM_CLOBBERS "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", \
                     "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"

/* Fill every ymm register, make system call `number`, and store them all:
   no compiled code runs in between. */
static long ymm_across_call(long number, const ymm_file in, ymm_file out) {
    long result = number;
    __asm__ volatile (EACH_YMM(LOAD_YMM) "syscall\n" EACH_YMM(STORE_YMM) "vzeroupper\n"
                      : "+a"(result) : [in] "r"(in), [out] "r"(out)
                      : "rcx", "r11", "memory", "cc", YMM_CLOBBERS);
    return result;
}

/* The same around `rounds` turns of a loop, for signals to come in. */
static void ymm_across_loop(long rounds, const ymm_file in, ymm_file out) {
    __asm__ volatile (EACH_YMM(LOAD_YMM) "1: dec %[n]\njnz 1b\n" EACH_YMM(STORE_YMM) "vzeroupper\n"
                      : [n] "+r"(rounds) : [in] "r"(in), [out] "r"(out)
                      : "memory", "cc", YMM_CLOBBERS);
}

static void ymm_now(ymm_file out) {
    __asm__ volatile (EACH_YMM(STORE_YMM) : : [out] "r"(out) : "memory");
}

static void ymm_pattern(ymm_file f, int seed) {
    for (int r = 0; r < 16; r++)
        for (int i = 0; i < 32; i++) f[r][i] = (unsigned char)(seed * 53 + r * 33 + i + 1);
}

/* Programs built without AVX never touch the upper halves, so a program
   or handler that starts clean finds them zero. */
static bool ymm_uppers_zero(void) {
    ymm_file now = { 0 };
    ymm_now(now);
    for (int r = 0; r < 16; r++)
        for (int i = 16; i < 32; i++) if (now[r][i]) return false;
    return true;
}

static void cpuid(uint32_t leaf, uint32_t *ebx, uint32_t *ecx) {
    uint32_t eax = leaf, edx;
    *ecx = 0;
    __asm__ volatile ("cpuid" : "+a"(eax), "=b"(*ebx), "+c"(*ecx), "=d"(edx));
}

/* How a program finds out (Intel's SDM, volume 1, 14.3): the CPU has AVX,
   and the kernel turned it on. */
static bool cpu_has_avx(void) {
    uint32_t ebx, ecx;
    cpuid(1, &ebx, &ecx);
    return (ecx & (1u << 28)) != 0;
}

static bool kernel_has_avx(void) {
    uint32_t ebx, ecx, low, high;
    cpuid(1, &ebx, &ecx);
    if (!(ecx & (1u << 27))) return false;      /* OSXSAVE: xgetbv works */
    __asm__ volatile ("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    return (low & 6) == 6;                      /* SSE and AVX state */
}

static bool cpu_has_avx2(void) {
    uint32_t ebx, ecx;
    cpuid(7, &ebx, &ecx);
    return (ebx & (1u << 5)) != 0;
}

/* Four of series() at once, compiled for AVX2. */
typedef double double4 __attribute__((vector_size(32)));
__attribute__((target("avx2"))) static void series4(double *out) {
    double4 seed = { 0, 1, 2, 3 }, x = seed + 0.5, sum = { 0 };
    for (int i = 1; i <= STEPS; i++) {
        x = x * 1.0000001 + 1.0 / i;
        sum += x / (i + seed);
    }
    memcpy(out, &sum, sizeof(sum));
}

/* Other values in every register in every thread, through many switches. */
static void *thread_ymm(void *arg) {
    ymm_file in, out;
    ymm_pattern(in, (int)(long)arg);
    for (int i = 0; i < 20000; i++) {
        ymm_across_call(SYS_SCHED_YIELD, in, out);
        if (memcmp(in, out, sizeof(in)) != 0) return (void *)1;
    }
    double sums[4];
    series4(sums);
    for (int i = 0; i < 4; i++) if (sums[i] != series(i)) return (void *)2;
    return NULL;
}

static volatile int ymm_dirty;
static void use_ymm(int sig) {
    (void)sig;
    if (!ymm_uppers_zero()) ymm_dirty++;
    ymm_file ones, out;
    memset(ones, 0xFF, sizeof(ones));
    ymm_across_loop(1, ones, out);
    handled++;
}

/* Spoil what the kernel left on the stack for sigreturn: every bit set in
   XSAVE's header and in MXCSR. The area is found by the xmm15 in it, which
   is at 400; MXCSR is at 24 and the header at 512. */
static ymm_file spoil_pattern;
static volatile bool spoiled;
static void spoil_frame(int sig) {
    (void)sig;
    unsigned char *p = __builtin_frame_address(0);
    for (int i = 0; i < 4096; i += 8) {
        if (memcmp(p + i, spoil_pattern[15], 16) != 0) continue;
        unsigned char *area = p + i - 400;
        memset(area + 24, 0xFF, 4);
        memset(area + 512, 0xFF, 64);
        spoiled = true;
        return;
    }
}

static void test_avx(void) {
    ymm_file in, out;
    pthread_t threads[THREADS];
    bool same = true;
    for (long i = 0; i < THREADS; i++) pthread_create(&threads[i], NULL, thread_ymm, (void *)i);
    for (int i = 0; i < THREADS; i++) {
        void *result;
        pthread_join(threads[i], &result);
        same &= result == NULL;
    }
    check(same, "AVX: threads at once keep their ymm registers");

    signal(SIGUSR1, use_ymm);
    handled = 0;
    parent = getpid();
    pthread_t sender;
    sending = true;
    pthread_create(&sender, NULL, send_signals, NULL);
    ymm_pattern(in, 9);
    same = true;
    while (sending && same) {
        ymm_across_loop(200000, in, out);
        same = memcmp(in, out, sizeof(in)) == 0;
    }
    pthread_join(sender, NULL);
    check(handled >= 50, "AVX: signals come while they are in use");
    check(same, "AVX: a signal handler leaves them alone");
    check(ymm_dirty == 0, "AVX: and starts with clean ones");

    ymm_pattern(in, 11);
    pid_t pid = (pid_t)ymm_across_call(SYS_FORK, in, out);
    same = memcmp(in, out, sizeof(in)) == 0;
    if (pid == 0) _exit(same ? 0 : 1);
    int status = child_status(pid);
    check(same && WIFEXITED(status) && WEXITSTATUS(status) == 0, "AVX: fork copies them");

    pid = fork();
    if (pid == 0) {
        char *args[] = { "/bin/fputest", "ymm", NULL };
        __asm__ volatile (EACH_YMM(LOAD_YMM) : : [in] "r"(in) : YMM_CLOBBERS);
        execv(args[0], args);
        _exit(2);
    }
    status = child_status(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "AVX: execve clears them");

    signal(SIGUSR2, spoil_frame);
    ymm_pattern(spoil_pattern, 13);
    long result = parent;
    register long signal_number __asm__("rsi") = SIGUSR2;
    __asm__ volatile (EACH_YMM(LOAD_YMM) "mov %[kill], %%eax\nsyscall\n" EACH_YMM(STORE_YMM) "vzeroupper\n"
                      : "=&a"(result), "+r"(signal_number)
                      : "D"((long)parent), [kill] "i"(SYS_KILL), [in] "r"(spoil_pattern), [out] "r"(out)
                      : "rcx", "r11", "memory", "cc", YMM_CLOBBERS);
    check(spoiled && result == 0 && memcmp(spoil_pattern, out, sizeof(out)) == 0,
          "AVX: sigreturn puts a spoiled frame right");
    set_mxcsr(0x1F80);
}

/* No AVX: the instruction must not quietly work, because nobody would save
   the registers. */
static void test_no_avx(void) {
    pid_t pid = fork();
    if (pid == 0) {
        __asm__ volatile ("vpxor %%ymm0, %%ymm0, %%ymm0" ::: "xmm0");
        _exit(0);
    }
    int status = child_status(pid);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGILL, "no AVX on this CPU: it is SIGILL");
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "mxcsr") == 0) return get_mxcsr() == 0x1F80 ? 0 : 1;
    if (argc > 1 && strcmp(argv[1], "ymm") == 0) return ymm_uppers_zero() ? 0 : 1;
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
    check(handled >= 50, "signals come while xmm registers are in use");
    check(kept, "a signal handler leaves xmm registers alone");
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

    check(kernel_has_avx() == cpu_has_avx(), "the kernel turns AVX on if the CPU has it");
    if (kernel_has_avx() && cpu_has_avx2()) test_avx();
    else if (!cpu_has_avx()) test_no_avx();

    printf("fputest: %d failure%s\n", failures, failures == 1 ? "" : "s");
    return failures;
}
