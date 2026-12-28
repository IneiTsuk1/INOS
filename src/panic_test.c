#include <stddef.h>
#include <stdint.h>
#include "panic_test.h"
#include "cpu.h"
#include "mutex.h"
#include "panic.h"
#include "print.h"
#include "smpcall.h"
#include "string.h"
#include "thread.h"

const char panic_test_kinds[] = "call | read | write | jump | stack | smash | printing | gs | all | stuck | report";

#define NOTHING_THERE 0xFFFFD80000000000ull     /* a kernel address nobody maps */

/* A thread that holds a mutex cannot be ended for its bug: the kernel stops. */
static struct mutex held;

static int fill_stack(int depth) {
    volatile char data[512];
    data[0] = (char)depth;
    if (depth == 1000000) return 0;     /* never: the stack runs out first */
    return fill_stack(depth + 1) + data[0];
}

static void stack_thread(void *arg) {
    (void)arg;
    mutex_lock(&held);
    fill_stack(0);
}

__attribute__((noinline)) static void smash(volatile char *from, int length) {
    volatile char name[16];
    for (int i = 0; i < length; i++) name[i] = from[i];
    __asm__ volatile ("" : : "r"(name) : "memory");
}

static void smash_thread(void *arg) {
    static char text[64];
    memset(text, 'A', sizeof(text));
    (void)arg;
    mutex_lock(&held);
    smash(text, 40);                    /* over the canary, RBP and the return address */
}

/* All the other CPUs at the same moment. */
static volatile int arrived;

static void panic_together(void *arg) {
    (void)arg;
    __atomic_add_fetch(&arrived, 1, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&arrived, __ATOMIC_ACQUIRE) < cpu_count - 1) __asm__ volatile ("pause");
    panic("CPU %d panics together with others", cpu_current()->index);
}

/* A CPU that no ordinary interrupt reaches. */
static volatile bool spinning;

static void spin_thread(void *arg) {
    (void)arg;
    __asm__ volatile ("cli");
    spinning = true;
    for (;;) __asm__ volatile ("pause");
}

bool panic_test(const char *kind) {
    if (strcmp(kind, "call") == 0) panic("a test, number %d", 42);
    if (strcmp(kind, "read") == 0) {
        (void)*(volatile int *)NOTHING_THERE;
    } else if (strcmp(kind, "write") == 0) {
        *(volatile int *)8 = 1;
    } else if (strcmp(kind, "jump") == 0) {
        void (*volatile nowhere)(void) = NULL;
        nowhere();
        __asm__ volatile ("");          /* so that it is a call, not a jump */
    } else if (strcmp(kind, "stack") == 0) {
        thread_create("deep", stack_thread, NULL);
        thread_sleep(5000);
    } else if (strcmp(kind, "smash") == 0) {
        thread_create("smash", smash_thread, NULL);
        thread_sleep(5000);
    } else if (strcmp(kind, "printing") == 0) {
        kprintf("%s\n", (const char *)NOTHING_THERE);       /* faults with the print lock held */
    } else if (strcmp(kind, "gs") == 0) {
        __asm__ volatile ("cli; wrmsr" : : "c"(0xC0000101), "a"(0x1000), "d"(0));
        cpu_current()->interrupts++;
    } else if (strcmp(kind, "all") == 0) {
        if (cpu_count > 1) smp_call_others(panic_together, NULL);   /* does not come back */
        panic_together(NULL);
    } else if (strcmp(kind, "stuck") == 0) {
        thread_create("stuck", spin_thread, NULL);
        while (cpu_count > 1 && !spinning) __asm__ volatile ("pause");
        panic("a test while another CPU has interrupts off");
    } else if (strcmp(kind, "report") == 0) {
        panic_break_report();
        panic("a test whose report has faults of its own");
    } else {
        return false;
    }
    return true;
}
