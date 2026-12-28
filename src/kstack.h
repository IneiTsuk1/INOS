#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "memory.h"

/* Kernel stacks with guard pages (step 40): every thread's, the one main
   runs on, each CPU's first one, and those for the exceptions that need one of
   their own (gdt.c).
   Each stack gets its own slot in a part of the address space kept for
   stacks. The page just below each stack is never mapped: a thread that
   runs off the bottom of its stack touches it and faults at once,
   instead of quietly writing over whatever lies below. The compiler sees to it
   that no function steps over the guard page: one with a big frame touches
   every page of it in turn (-fstack-clash-protection).

   A new stack is all zeros. So nothing an ended thread left on it can leak,
   and how deep a stack has ever been shows in how much of it still is zero. */

#define KSTACK_SIZE 16384           /* 4 pages for each thread */
#define KSTACK_MAIN_SIZE 65536      /* main's: the kernel's shell runs on it */

#define KSTACK_COUNT 1024
#define KSTACK_AREA_END (KSTACK_AREA + (uint64_t)KSTACK_COUNT * (PAGE_SIZE + KSTACK_SIZE) + \
                         PAGE_SIZE + KSTACK_MAIN_SIZE)

/* Map a new stack. Returns its lowest address, or NULL if out of memory
   or out of slots. The stack's top is that plus KSTACK_SIZE. `name` says
   whose it is, for lists. */
void *kstack_alloc(const char *name);

/* Unmap a stack and give its frames back. */
void kstack_free(void *stack);

/* Make main's stack, once. NULL if out of memory. */
void *kstack_main(void);

/* Go on in `function` on the stack that ends at `top`. The old stack is
   left as it is. */
__attribute__((noreturn)) void kstack_run_on(void *top, void (*function)(void));

/* Is `address` inside one of the guard pages? */
bool kstack_is_guard(uint64_t address);

/* Is it in the guard page of this very stack (from kstack_alloc; NULL: no)? */
bool kstack_guards(const void *stack, uint64_t address);

/* The mapped stack that `address` is in. False if it is in none. Takes no
   lock and follows no pointer: for a panic. */
bool kstack_bounds(uint64_t address, uint64_t *low, uint64_t *high);

/* Stack number `index` (0: main's): false if there is none. */
struct kstack_info {
    char name[16];
    uint64_t size, deepest;         /* bytes, and how many were ever used */
};
bool kstack_info(int index, struct kstack_info *out);

/* How many stacks there are, and the most that any thread's, or any other
   of KSTACK_SIZE, has ever used, also one that is gone by now. */
void kstack_stats(int *count, uint64_t *deepest, char deepest_name[16]);
