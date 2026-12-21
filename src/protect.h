#pragma once
#include <stdbool.h>
#include <stdint.h>

/* SMEP and SMAP (step 39): two CPU features that stop the kernel from
   using user memory by mistake.
   SMEP (Supervisor Mode Execution Prevention): the CPU refuses to run
   code from a user page while in ring 0.
   SMAP (Supervisor Mode Access Prevention): the CPU refuses to read or
   write a user page while in ring 0, unless the AC flag is set. */

/* Does this CPU have them? Set by protect_init_cpu on the BSP. */
extern bool smep_supported, smap_supported;

/* Turn on what this CPU supports. Called on every CPU as it starts. */
void protect_init_cpu(void);

/* Switch both on or off on every CPU (for the demo). */
void protect_set(bool on);

/* Print whether each one is on. */
void protect_status(void);

/* Open and close a window in which the kernel may touch user memory:
   stac sets the AC flag, clac clears it. Keep the window short, and
   never block or sleep inside it. The instructions only exist on CPUs
   with SMAP, so check first. */
static inline void user_access_begin(void) {
    if (smap_supported) __asm__ volatile ("stac" : : : "memory");
}

static inline void user_access_end(void) {
    if (smap_supported) __asm__ volatile ("clac" : : : "memory");
}
