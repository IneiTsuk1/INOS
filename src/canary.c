#include <stdbool.h>
#include "canary.h"
#include "print.h"
#include "console.h"
#include "idt.h"
#include "thread.h"
#include "cpu.h"

/* Does the CPU have RDRAND? CPUID leaf 1, ECX bit 30. */
static bool have_rdrand(void) {
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    return ecx & (1u << 30);
}

/* RDRAND asks the CPU's own random number generator. It sets the carry
   flag when it worked; it can fail for a moment, so try a few times. */
static bool rdrand(uint64_t *value) {
    for (int i = 0; i < 10; i++) {
        bool ok;
        __asm__ volatile ("rdrand %0" : "=r"(*value), "=@ccc"(ok));
        if (ok) return true;
    }
    return false;
}

static uint64_t rdtsc(void) {
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

static bool rdrand_works;

/* No canary in here: an AP calls it before its GS is set up. */
__attribute__((no_stack_protector)) uint64_t canary_new(void) {
    uint64_t value;
    if (!rdrand_works || !rdrand(&value)) {
        /* Weak fallback: the time-stamp counter, which an attacker could
           guess roughly. Mixed so that nearby counts differ a lot. */
        value = rdtsc() * 0x9E3779B97F4A7C15ull;
    }
    /* Make the lowest byte zero, as Linux and glibc do. The canary is the
       first byte an overflow upwards reaches, and string functions stop at
       a zero byte, so a string copy can neither write the whole canary
       back nor print it out. */
    return value & ~0xFFull;
}

/* No canary in here: GS is not set up when it starts. */
__attribute__((no_stack_protector)) const char *canary_init(void) {
    struct cpu *c = &cpus[0];
    c->self = c;
    cpu_set_gs(c);                  /* now gs:16 is c->stack_canary */
    rdrand_works = have_rdrand();
    c->stack_canary = canary_new();
    return rdrand_works ? "RDRAND" : "the time-stamp counter (weak: no RDRAND on this CPU)";
}

/* Called by the compiler's check when a canary has changed: a buffer
   overflow has written over this function's stack frame, perhaps its
   return address too. Returning is not safe, so never return. */
__attribute__((noreturn)) void __stack_chk_fail(void) {
    struct thread *t = thread_current();
    kprintf_error("\n[kernel] thread %d (%s): stack smashing detected, a canary was overwritten\n",
                  t->id, t->name);
    if (t->id > 0 && t->mutexes_held == 0) {     /* not main or an idle thread */
        kprintf_error("[kernel] ending the thread.\n");
        idt_count_kernel_fault();
        thread_exit();
    }
    kprintf_error("*** KERNEL PANIC: stack smashed in a thread we cannot end ***\nSystem halted.\n");
    console_take_over();
    for (;;) __asm__ volatile ("cli; hlt");
}
