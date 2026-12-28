#include "smpcall.h"
#include "cpu.h"
#include "lapic.h"
#include "lock.h"
#include "nmi.h"

volatile bool smp_calls_ready;
static struct lock call_lock;          /* one cross-CPU call at a time */
LOCK_STATS(smpcall, &call_lock, "cross-CPU calls");
static volatile int calls_done;        /* how many CPUs have finished it */

void smp_call_poll(void) {
    if (!smp_calls_ready) return;
    struct cpu *c = cpu_current();
    /* Take the request (clearing the flag), then run it. The sender
       does not change call_fn or call_arg until we count ourselves done. */
    if (!__atomic_exchange_n(&c->call_pending, false, __ATOMIC_ACQ_REL)) return;
    c->call_fn(c->call_arg);
    c->calls++;
    __atomic_fetch_add(&calls_done, 1, __ATOMIC_RELEASE);
}

/* Send the call to CPU `only`, or to all others if `only` is -1, and wait. */
static void call_cpus(int only, void (*fn)(void *), void *arg) {
    lock_acquire(&call_lock);           /* while we spin here, we still answer calls */
    struct cpu *me = cpu_current();
    calls_done = 0;
    int sent = 0;
    for (int i = 0; i < cpu_count; i++) {
        struct cpu *c = &cpus[i];
        if (c == me || !c->online || (only >= 0 && i != only)) continue;
        c->call_fn = fn;
        c->call_arg = arg;
        __atomic_store_n(&c->call_pending, true, __ATOMIC_RELEASE);
        lapic_send_ipi(c->lapic_id, CALL_VECTOR);
        sent++;
    }
    while (__atomic_load_n(&calls_done, __ATOMIC_ACQUIRE) < sent) {
        watchdog_poll_quietly();
        __asm__ volatile ("pause");
    }
    lock_release(&call_lock);
}

void smp_call(int cpu, void (*fn)(void *), void *arg) {
    uint64_t flags = interrupts_off();      /* so we stay on this CPU while we check */
    bool here = cpu == cpu_current()->index;
    interrupts_restore(flags);
    if (here) fn(arg);
    else call_cpus(cpu, fn, arg);
}

void smp_call_others(void (*fn)(void *), void *arg) {
    call_cpus(-1, fn, arg);
}
