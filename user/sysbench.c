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
    return 0;
}
