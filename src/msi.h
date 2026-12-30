#pragma once
#include <stdint.h>
#include "pci.h"

/* Message-signalled interrupts for any PCI driver (item 82): the device
   writes a message to memory, and the local APIC of the CPU the address
   names takes it as an interrupt. Each gets a vector of its own, shared
   with nobody, so the handler knows at once what it is about.

   (msix.c, step 42, does this by hand for the e1000e's four queues.) */
#define MSI_POOL_SIZE 32

typedef void (*msi_handler)(void *context);

/* Switch on up to `wanted` interrupts for the device: with MSI-X, table
   entry n calls handler(contexts[n]) on CPU n % cpu_count; with plain
   MSI, there is only entry 0. Its old INTx line is switched off. Returns
   how many are on; 0 if it has neither kind (or no vector is left): poll.
   The handler runs with interrupts off and may not sleep. A driver calls
   device_interrupts (driver.h), which ends here. */
int msi_enable(const struct pci_device *d, int wanted, msi_handler handler, void *const *contexts);

/* The device sends none any more, and its vectors are free. When this returns, its
   handler is not running on any CPU, so do not call it from there. */
void msi_disable(const struct pci_device *d);

/* How many vectors the device has. */
int msi_vectors(const struct pci_device *d);

/* One interrupt for what is no PCI device but sends messages all the same:
   the address and data that it must write. False if no vector is left. */
bool msi_take(msi_handler handler, void *context, uint32_t *address, uint32_t *data);

/* Called by interrupt_dispatch for MSI_POOL_FIRST + index. */
void msi_dispatch(int index);
