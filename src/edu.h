#pragma once
#include <stdbool.h>
#include <stdint.h>

/* A driver for QEMU's "edu" device (step 42): a small PCI card made for
   teaching. It can raise an interrupt whenever we ask, as an MSI, a message
   that goes straight to a CPU's local APIC; and it can copy memory to itself
   and back (DMA), at any address we say: for trying what the IOMMU stops. */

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

/* Have the card copy `bytes` (up to 4096) from memory at `phys` into itself, or
   from itself to there. False if the card is not there or did not finish. That
   it finished does not mean that it was let through. */
bool edu_dma(uint64_t phys, uint32_t bytes, bool to_memory);

/* What the kernel remembers about the card. */
struct device_guard *edu_guard(void);

/* Called by interrupt_dispatch for MSI_VECTOR. */
void edu_interrupt(void);
