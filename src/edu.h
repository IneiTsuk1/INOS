#pragma once
#include <stdbool.h>
#include <stdint.h>

/* A driver for QEMU's "edu" device (step 42): a small PCI card made for
   teaching. We use it for one thing: it can raise an interrupt whenever we
   ask, as an MSI, a message that goes straight to a CPU's local APIC. */

/* Find the card, map its registers, and switch it to MSI on CPU 0.
   False if there is no card (QEMU needs -device edu). */
bool edu_init(void);

/* Is the card there and using MSI? */
bool edu_present(void);

/* Send the card's MSI to CPU number `cpu` from now on. */
bool edu_route(int cpu);

/* Ask the card to raise an interrupt, and wait (up to 100 ms) until it
   has been handled. Returns the CPU that handled it, or -1. */
int edu_raise(void);

/* Which CPU the MSI goes to, and how often it came on each CPU. */
int edu_target(void);
uint64_t edu_count(int cpu);
uint64_t edu_total(void);      /* on all CPUs (step 43) */

/* Called by interrupt_dispatch for MSI_VECTOR. */
void edu_interrupt(void);
