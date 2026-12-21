#pragma once
#include <stdint.h>

/* Stack canaries (step 40). The compiler (-fstack-protector-strong) puts
   a secret value, the canary, between a function's local arrays and its
   saved return address, and checks it before the function returns. A
   buffer overflow that reaches the return address must write over the
   canary first, so the check catches it and calls __stack_chk_fail.

   Every thread has a canary of its own. The compiler reads it from gs:16,
   the stack_canary field of this CPU's struct cpu, and the scheduler puts
   the next thread's canary there on every switch. */

/* Point GS at the boot CPU's struct cpu and give it a random canary. Call
   it first thing in kmain, before any function with a canary runs.
   Returns where the random value came from, to print later: it runs too
   early to print anything itself. */
const char *canary_init(void);

/* A new random canary, for a new thread or a CPU's idle thread. */
uint64_t canary_new(void);
