#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The kernel's random numbers: good enough for keys (docs/security.md).

   A secret key of 32 bytes makes the numbers with ChaCha20, and each time
   the key is replaced by some of what it made, so that who reads the
   kernel's memory later cannot work out earlier numbers. Everything that
   others cannot know is mixed into the key with SHA-256: the CPU's own
   random numbers (RDSEED, RDRAND), the moments when interrupts come, and
   at boot the small differences between two clocks. No source has to be
   good on its own, and a bad one does no harm. */

/* At the start of the boot: what the CPU has. Numbers can be had from here
   on, but on a CPU without RDRAND they are weak until random_gather. */
void random_init(void);

/* Once there is a reference clock (refclock_init): measure how it and the
   TSC drift against each other. Makes the numbers strong on any CPU. */
void random_gather(void);

/* Fill `out`; and one 64-bit number. From anywhere but an NMI. */
void random_bytes(void *out, size_t length);
uint64_t random_u64(void);

/* Mix in something that others cannot know, such as when or what a device
   said. Nothing is taken for granted about it. */
void random_add(const void *data, size_t length);

/* A device's interrupt came: its moment is noted. Cheap. */
void random_interrupt(uint64_t vector);

/* Has the key had 256 bits that cannot be guessed? */
bool random_is_strong(void);

/* For the `random` command. */
void random_list(void);
