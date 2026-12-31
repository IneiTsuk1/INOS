#include <stdbool.h>
#include "thread.h"
#include "thread_internal.h"
#include "smpcall.h"
#include "lock.h"
#include "cpu.h"
#include "cpupower.h"
#include "cpu_features.h"
#include "lapic.h"
#include "tsc.h"
#include "profile.h"
#include "nmi.h"

/* What a CPU does when it has nothing to do. */

/* How an idle CPU waits. hlt stops it until an interrupt. mwait (where
   CPUID says the CPU has MONITOR/MWAIT) also stops it, and real CPUs can
   use it to enter deeper power-saving states; it also wakes when another
   CPU writes the watched line (idle_wake), which poke_cpu does before its
   IPI. The IPI stays: some CPUs (and QEMU) only wake mwait by interrupt. */
static bool use_mwait;
static volatile uint32_t mwait_hint;        /* 0: C1, which wakes up fastest */

static void look_again(void *arg) {
    (void)arg;
}

void idle_deep(bool on) {
    mwait_hint = on ? cpupower_deepest_idle() : 0;
    if (mwait_hint) smp_call_others(look_again, NULL);      /* those that wait already chose the other */
}

void idle_init(void) {
    use_mwait = cpu_on.monitor = cpu_has.monitor;
}

bool idle_set_mwait(bool on) {
    if (on && !cpu_has.monitor) return false;
    use_mwait = cpu_on.monitor = on;
    return true;
}

bool idle_mwait(void) {
    return use_mwait;
}

bool idle_have_mwait(void) {
    return cpu_has.monitor;
}

/* Halt until an interrupt (or a write to idle_wake), with interrupts off
   on entry and on again afterwards; count the time. */
static void idle_halt(struct cpu *c) {
    uint64_t start = tsc_now();
    c->halt_start = start;
    if (use_mwait) {
        __asm__ volatile ("monitor" : : "a"(&c->idle_wake), "c"(0), "d"(0));
        /* A wake written after the last look but before monitor would be
           missed: look once more now that the line is watched. */
        if (c->queue.length == 0 && !c->need_switch) {
            __asm__ volatile ("sti; mwait" : : "a"(mwait_hint), "c"(0));
        } else {
            __asm__ volatile ("sti");
        }
    } else {
        __asm__ volatile ("sti; hlt");
    }
    uint64_t flags = interrupts_off();          /* schedule() may have counted it already */
    if (c->halt_start) c->halted_tsc += tsc_now() - c->halt_start;
    c->halt_start = 0;
    c->halts++;
    interrupts_restore(flags);
}

/* The idle thread: tidy up, look for work, and sleep until an interrupt. */
void idle_main(void *arg) {
    (void)arg;
    for (;;) {
        thread_reap();
        if (cpu_current()->queue.length > 0 || steal_a_thread()) {
            thread_yield();             /* run what is in our queue now */
            continue;
        }
        /* Nothing to do: stop the timer (lapic.c, tickless idle) and halt
           until an interrupt. Interrupts are off from the last check until
           hlt, and "sti; hlt" lets none in between: an IPI that comes
           after the check wakes the hlt instead of being missed. The
           profiler wants idle samples, so the timer runs while it does. */
        __asm__ volatile ("cli");
        if (cpu_current()->queue.length == 0) {
            if (profile_running() || watchdog_needs_tick(cpu_current()->index)) lapic_timer_resume();
            else lapic_timer_stop();
        }
        /* A thread made ready on a busy CPU just now, before it could
           see our timer stopped? Then look again instead of halting. */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (work_elsewhere()) {
            __asm__ volatile ("sti");
            continue;
        }
        idle_halt(cpu_current());
    }
}
