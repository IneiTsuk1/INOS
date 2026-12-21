#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Kernel thread stacks with guard pages (step 40).
   Each stack gets its own slot in a part of the address space kept for
   stacks. The page just below each stack is never mapped: a thread that
   runs off the bottom of its stack touches it and faults at once,
   instead of quietly writing over whatever lies below. */

#define KSTACK_SIZE 16384           /* 4 pages for each thread */

/* Map a new stack. Returns its lowest address, or NULL if out of memory
   or out of slots. The stack's top is that plus KSTACK_SIZE. */
void *kstack_alloc(void);

/* Unmap a stack and give its frames back. */
void kstack_free(void *stack);

/* Is `address` inside one of the guard pages? */
bool kstack_is_guard(uint64_t address);
