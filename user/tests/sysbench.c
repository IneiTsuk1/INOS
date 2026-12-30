/* sysbench: how long one system call takes, with int 0x80 and with the
   syscall instruction. Both ask for getpid, which does almost nothing in
   the kernel, so what is measured is the trip in and out. */
#include "libc.h"
#include "sys/syscall.h"            /* SYS_GETPID: this measures the raw call */

#define CALLS 100000

static inline uint64_t rdtsc(void) {
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

static inline int64_t getpid_int80(void) {
    int64_t result;
    __asm__ volatile ("int $0x80" : "=a"(result) : "a"(SYS_GETPID), "D"(0), "S"(0) : "memory");
    return result;
}

static inline int64_t getpid_syscall(void) {
    int64_t result;
    __asm__ volatile ("syscall" : "=a"(result) : "a"(SYS_GETPID), "D"(0), "S"(0)
                      : "rcx", "r11", "memory");
    return result;
}

static inline int64_t clock_syscall(struct timespec *ts) {
    int64_t result;
    __asm__ volatile ("syscall" : "=a"(result) : "a"(SYS_CLOCK_GETTIME), "D"(CLOCK_MONOTONIC), "S"(ts)
                      : "rcx", "r11", "memory");
    return result;
}

static void report(const char *name, uint64_t cycles, uint64_t ms) {
    print(name);
    print_number(cycles / CALLS);
    print(" TSC cycles per call (");
    print_number(CALLS);
    print(" calls in ");
    print_number(ms);
    print(" ms)\n");
}

int main(void) {
    int pid = getpid();
    /* Each is run twice; the second, warm run is the one reported. */
    uint64_t cycles = 0, ms = 0;
    for (int round = 0; round < 2; round++) {
        uint64_t start_ms = uptime(), start = rdtsc();
        for (int i = 0; i < CALLS; i++) {
            if (getpid_int80() != pid) { print_error("int 0x80 gave the wrong answer\n"); return 1; }
        }
        cycles = rdtsc() - start;
        ms = uptime() - start_ms;
    }
    report("int 0x80: ", cycles, ms);
    uint64_t int80 = cycles;

    for (int round = 0; round < 2; round++) {
        uint64_t start_ms = uptime(), start = rdtsc();
        for (int i = 0; i < CALLS; i++) {
            if (getpid_syscall() != pid) { print_error("syscall gave the wrong answer\n"); return 1; }
        }
        cycles = rdtsc() - start;
        ms = uptime() - start_ms;
    }
    report("syscall:  ", cycles, ms);
    if (cycles) {
        print("syscall is ");
        print_number(int80 * 10 / cycles / 10);
        print(".");
        print_number(int80 * 10 / cycles % 10);
        print(" times as fast\n");
    }

    /* The library's fast paths: getpid keeps the id, clock_gettime reads
       the time page (no system call at all). */
    uint64_t call = 0, fast = 0;
    struct timespec a, b;
    for (int round = 0; round < 2; round++) {
        uint64_t start = rdtsc();
        for (int i = 0; i < CALLS; i++) clock_syscall(&a);
        call = rdtsc() - start;
        start = rdtsc();
        for (int i = 0; i < CALLS; i++) clock_gettime(CLOCK_MONOTONIC, &b);
        fast = rdtsc() - start;
    }
    print("clock_gettime: ");
    print_number(call / CALLS);
    print(" TSC cycles by system call, ");
    print_number(fast / CALLS);
    print(" from the time page\n");
    /* The two must agree: the page's time is never behind the kernel's. */
    clock_syscall(&a);
    clock_gettime(CLOCK_MONOTONIC, &b);
    int64_t behind = (a.tv_sec - b.tv_sec) * 1000000000ll + (a.tv_nsec - b.tv_nsec);
    if (behind > 0) { print_error("the time page is behind the kernel's clock\n"); return 1; }
    uint64_t start = rdtsc();
    for (int i = 0; i < CALLS; i++) {
        if (getpid() != pid) { print_error("getpid gave the wrong answer\n"); return 1; }
    }
    print("getpid: ");
    print_number((rdtsc() - start) / CALLS);
    print(" TSC cycles from the library's copy\n");
    if (fast < call) print("the time page is faster than the system call\n");
    return 0;
}
