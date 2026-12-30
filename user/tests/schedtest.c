/* schedtest: how the CPUs are shared (docs/syscalls.md): the classes and
   reservations of sched_setattr, cpu_limit and RLIMIT_CPU. Needs root. Its
   programs compete on CPU 0. Prints what it checks; exits with the number of
   failures. */
#include "caps.h"
#include "libc.h"
#include "sched.h"
#include "sys/resource.h"

#define MS 1000000ull                   /* in ns */

static int failures;

static void check(bool ok, const char *what) {
    printf("  %-62s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

static void spin_for_ever(void) {
    volatile unsigned long count = 0;
    for (;;) count++;
}

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

/* The CPU time of program `pid` so far, in us, from /proc/tasks. */
static uint64_t cpu_time(int pid) {
    char line[200];
    unsigned long us = 0, found = 0;
    int id;
    FILE *f = fopen("/proc/tasks", "r");
    if (f == NULL) return 0;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%d %*d %*d %*u %*s %*d %*d %lu", &id, &us) == 2 && id == pid) found = us;
    }
    fclose(f);
    return found;
}

static int set(int id, unsigned policy, uint64_t runtime_ms, uint64_t period_ms) {
    struct sched_attr a = { .size = sizeof(a), .policy = policy, .runtime_ns = runtime_ms * MS, .period_ns = period_ms * MS };
    return sched_setattr(id, &a);
}

/* A child that computes on CPU 0 until it is killed. */
static int start_spinner(void) {
    int pid = fork();
    if (pid == 0) spin_for_ever();
    return pid;
}

static void stop(int pid) {
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

/* ---- What the calls accept ---- */

static bool fails_with(int result, int error) {
    return result == -1 && errno == error;
}

static void test_arguments(void) {
    struct { struct sched_attr a; uint64_t more; } big = { { .size = sizeof(big) }, 0 };
    struct sched_attr a = { .size = sizeof(a), .policy = 77, .nice = 77 };
    check(sched_getattr(0, &a) == 0 && a.policy == SCHED_NORMAL && a.nice == 0 && a.size == sizeof(a), "sched_getattr of a new program");
    a.size = sizeof(a) - 1;
    check(fails_with(sched_setattr(0, &a), EINVAL), "a struct that is too small: EINVAL");
    check(sched_setattr(0, &big.a) == 0, "a longer one from the future, with 0 in what is new");
    big.more = 1;
    big.a.size = sizeof(big);
    check(fails_with(sched_setattr(0, &big.a), E2BIG), "and with something we do not know: E2BIG");
    a = (struct sched_attr){ .size = sizeof(a), .reserved = 1 };
    check(fails_with(sched_setattr(0, &a), EINVAL), "reserved is not 0: EINVAL");
    check(fails_with(sched_setattr(0, (void *)8), EFAULT), "a bad pointer: EFAULT");
    check(fails_with(set(0, 99, 0, 0), EINVAL), "no such class: EINVAL");
    check(fails_with(set(0, SCHED_NORMAL, 1, 10), EINVAL), "a runtime without a reservation: EINVAL");
    check(fails_with(set(0, SCHED_DEADLINE, 20, 10), EINVAL), "more runtime than period: EINVAL");
    check(fails_with(set(0, SCHED_DEADLINE, 9, 10), EBUSY), "90% of a CPU: EBUSY");
    check(fails_with(set(99999999, SCHED_IDLE, 0, 0), ESRCH), "no such thread: ESRCH");
    check(fails_with(cpu_limit(0, -2), EINVAL) && cpu_limit(0, -1) == 0, "cpu_limit: no limit at first");
}

static void test_rights(void) {
    int status, pid = fork();
    if (pid == 0) {
        if (setgid(65534) != 0 || setuid(65534) != 0) _exit(1);
        if (!fails_with(set(0, SCHED_DEADLINE, 1, 100), EPERM)) _exit(2);
        if (set(0, SCHED_IDLE, 0, 0) != 0) _exit(3);
        if (cpu_limit(0, 50) != 0 || cpu_limit(0, 40) != 50) _exit(4);
        if (!fails_with(cpu_limit(0, 60), EPERM) || !fails_with(cpu_limit(0, 0), EPERM)) _exit(5);
        if (!fails_with(cpu_limit(1, 50), EPERM)) _exit(6);
        /* What it starts is an idle one with the same limit. */
        int child = fork();
        struct sched_attr a = { .size = sizeof(a) };
        if (child == 0) _exit(sched_getattr(0, &a) == 0 && a.policy == SCHED_IDLE && cpu_limit(0, -1) == 40 ? 0 : 1);
        waitpid(child, &status, 0);
        _exit(status == 0 ? 0 : 7);
    }
    waitpid(pid, &status, 0);
    if (status) printf("  (step %d)\n", WEXITSTATUS(status));
    check(status == 0, "a user may give up CPU time, but not take or reserve it");
    pid = fork();
    if (pid == 0) {                     /* root, but without CAP_RESOURCES */
        if (caps_limit(CAP_ALL & ~CAP_RESOURCES) != (CAP_ALL & ~CAP_RESOURCES)) _exit(1);
        if (!fails_with(set(0, SCHED_DEADLINE, 1, 100), EPERM)) _exit(2);
        if (cpu_limit(0, 50) != 0 || !fails_with(cpu_limit(0, 0), EPERM)) _exit(3);
        _exit(0);
    }
    waitpid(pid, &status, 0);
    if (status) printf("  (step %d)\n", WEXITSTATUS(status));
    check(status == 0, "nor may root without CAP_RESOURCES");
}

/* ---- Who gets the CPU ---- */

static void test_idle_class(void) {
    int normal = start_spinner(), idle = start_spinner();
    check(set(idle, SCHED_IDLE, 0, 0) == 0, "make a program an idle one");
    uint64_t n = cpu_time(normal), i = cpu_time(idle);
    usleep(600000);
    n = cpu_time(normal) - n;
    i = cpu_time(idle) - i;
    printf("  (normal %lu ms, idle %lu ms)\n", n / 1000, i / 1000);
    check(n > 0 && i * 20 < n, "it gets next to nothing while another wants the CPU");
    stop(normal);
    i = cpu_time(idle);
    usleep(300000);
    check(cpu_time(idle) - i > 100000, "and the CPU when nobody else does");
    stop(idle);
}

static void test_reservation(void) {
    int others[3], mine = start_spinner();
    for (int i = 0; i < 3; i++) others[i] = start_spinner();
    check(set(mine, SCHED_DEADLINE, 50, 100) == 0, "reserve 50 ms of every 100 for one of four programs");
    struct sched_attr a = { .size = sizeof(a) };
    check(sched_getattr(mine, &a) == 0 && a.policy == SCHED_DEADLINE && a.period_ns / MS == 100, "sched_getattr shows it");
    check(fails_with(set(others[0], SCHED_DEADLINE, 50, 100), EBUSY), "CPU 0 cannot promise that twice: EBUSY");
    cpu_set_t other;
    CPU_ZERO(&other);
    CPU_SET(1, &other);
    int moved = sched_setaffinity(mine, sizeof(other), &other);
    check(fails_with(moved, EBUSY) || fails_with(moved, EINVAL), "it stays on the CPU that keeps its reservation");
    /* If the host stops this virtual machine meanwhile, that counts as time of
       whoever was on the CPU: so up to three times. */
    unsigned percent = 0;
    uint64_t o = 0;
    for (int i = 0; i < 3 && percent < 44; i++) {
        uint64_t start = now_us(), m = cpu_time(mine);
        o = cpu_time(others[0]);
        usleep(1000000);
        m = cpu_time(mine) - m;
        o = cpu_time(others[0]) - o;
        percent = (unsigned)(m * 100 / (now_us() - start));
        printf("  (it got %u%% of the CPU; one of the others %lu ms)\n", percent, o / 1000);
    }
    check(percent >= 44, "it gets its half, not a quarter");
    check(o > 50000, "and the others get the rest");
    check(set(mine, SCHED_NORMAL, 0, 0) == 0 && set(others[0], SCHED_DEADLINE, 50, 100) == 0, "given back, another can have it");
    stop(others[0]);
    check(set(others[1], SCHED_DEADLINE, 50, 100) == 0, "also when its owner has ended");
    for (int i = 1; i < 3; i++) stop(others[i]);
    stop(mine);
}

/* How late a program that sleeps 20 ms at a time wakes up, in us: the middle
   one of 25 times, while three others compute. */
static unsigned lateness(bool reserved) {
    unsigned late[25];
    if (reserved && set(0, SCHED_DEADLINE, 2, 20) != 0) return 1u << 30;
    for (int i = 0; i < 25; i++) {
        uint64_t due = now_us() + 20000;
        usleep(20000);
        uint64_t now = now_us();
        unsigned this_late = now > due ? (unsigned)(now - due) : 0;
        int at = i;
        for (; at > 0 && late[at - 1] > this_late; at--) late[at] = late[at - 1];
        late[at] = this_late;
    }
    if (reserved) set(0, SCHED_NORMAL, 0, 0);
    return late[12];
}

static void test_lateness(void) {
    int others[3];
    for (int i = 0; i < 3; i++) others[i] = start_spinner();
    unsigned without = lateness(false), with = lateness(true);
    printf("  (it wakes %u us late, with a reservation %u us)\n", without, with);
    check(with < 10000 && with < without, "with 2 ms of every 20 reserved, a sleeper wakes on time");
    for (int i = 0; i < 3; i++) stop(others[i]);
}

/* ---- Limits ---- */

static void test_cpu_limit(void) {
    int pid = start_spinner();
    check(cpu_limit(pid, 25) == 0, "limit a program to 25% of a CPU");
    usleep(200000);
    uint64_t start = now_us(), used = cpu_time(pid);
    usleep(1000000);
    used = cpu_time(pid) - used;
    unsigned percent = (unsigned)(used * 100 / (now_us() - start));
    printf("  (it got %u%%)\n", percent);
    check(percent >= 15 && percent <= 35, "it gets about that");
    check(cpu_limit(pid, 1) == 25, "now 1%: it owes a lot of time");
    usleep(300000);
    start = now_us();
    stop(pid);
    check(now_us() - start < 1000000, "it can be killed while it waits");
}

static volatile int warnings;

static void on_warning(int sig) {
    (void)sig;
    warnings++;
}

/* A child that may use `soft` seconds, and `hard` at the very most. */
static int start_with_limit(uint64_t soft, uint64_t hard, bool catches) {
    int pid = fork();
    if (pid == 0) {
        struct rlimit r = { soft, hard };
        if (catches) signal(SIGXCPU, on_warning);
        if (setrlimit(RLIMIT_CPU, &r) != 0) _exit(1);
        while (warnings == 0) { }
        spin_for_ever();
    }
    return pid;
}

static void test_rlimit(void) {
    cpu_set_t all;                              /* these need seconds: not one after the other */
    CPU_ZERO(&all);
    all.bits[0] = ~0ul;
    sched_setaffinity(0, sizeof(all), &all);
    int status, soft = start_with_limit(1, 5, false), hard = start_with_limit(1, 2, true);
    waitpid(soft, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGXCPU, "RLIMIT_CPU: SIGXCPU after 1 s of CPU time");
    waitpid(hard, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "one that catches it is killed after 2 s");
}

int main(void) {
    if (geteuid() != 0) {
        fprintf(stderr, "schedtest: run it as root\n");
        return 1;
    }
    cpu_set_t first;
    CPU_ZERO(&first);
    CPU_SET(0, &first);
    if (sched_setaffinity(0, sizeof(first), &first) != 0) return 1;     /* its children too */
    printf("schedtest: classes, reservations and limits\n");
    test_arguments();
    test_rights();
    test_idle_class();
    test_reservation();
    test_lateness();
    test_cpu_limit();
    test_rlimit();
    printf("schedtest: %d failed\n", failures);
    return failures;
}
