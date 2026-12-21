#pragma once
#include <stdbool.h>

/* Run a function on other CPUs, and wait for it to finish (step 38).
   Linux calls this smp_call_function. It is built on an IPI: the other
   CPU runs `fn` in its interrupt handler, so `fn` must be short and must
   not sleep. */

/* Run fn(arg) on CPU number `cpu` (on this one, just call it). */
void smp_call(int cpu, void (*fn)(void *), void *arg);

/* Run fn(arg) on every other online CPU. */
void smp_call_others(void (*fn)(void *), void *arg);

/* Run a call that is waiting for this CPU, if there is one. The IPI
   handler calls it, and so does every spinlock while it waits: a CPU
   spinning with interrupts off would otherwise never answer. */
void smp_call_poll(void);

/* Set once this CPU's GS is ready (cpu_init_bsp): before that,
   smp_call_poll must not look for "this CPU". */
extern volatile bool smp_calls_ready;
