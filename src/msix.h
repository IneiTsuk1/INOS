#pragma once
#include <stdbool.h>
#include <stdint.h>

/* MSI-X with QEMU's e1000e network card (step 42). A card with MSI-X has
   a table of messages in its own memory, one per interrupt it can raise.
   The e1000e has five: one per receive queue (2), one per transmit queue
   (2), and one for everything else. We give each of the four queues its
   own vector and its own CPU: one interrupt per CPU. The driver (e1000e.c)
   uses the two receive queues and the first transmit queue; the card can
   also raise any of its interrupts on request, for the msix command. */

#define MSIX_QUEUES 4

/* Find the card, reset it, fill in its MSI-X table and switch MSI-X on.
   False if there is no e1000e (QEMU's q35 machine has one by default). */
bool msix_init(void);

bool msix_present(void);

/* Send queue `queue`'s interrupt to CPU number `cpu`. */
bool msix_route(int queue, int cpu);

/* Make queue `queue` raise its interrupt, and wait (up to 100 ms) until it
   is handled. Returns the CPU that handled it, or -1. */
int msix_raise(int queue);

/* Where each queue's interrupt goes, how often it came because msix_raise
   asked for it, and how often in all. */
int msix_target(int queue);
uint64_t msix_count(int queue);
uint64_t msix_total(int queue);
const char *msix_queue_name(int queue);

/* The card's registers (BAR 0), for the packet driver in e1000e.c
   (step 46), or NULL if there is no card. */
volatile uint32_t *msix_card_registers(void);

/* The card's guard (devguard.h). */
struct device_guard *msix_card_guard(void);

/* Called by interrupt_dispatch for MSIX_VECTOR_FIRST + queue. */
void msix_interrupt(int queue);
