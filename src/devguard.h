#pragma once
#include <stdint.h>
#include "pci.h"

/* What the kernel remembers about each device that a driver uses, so that a
   device that breaks its own rules is found out.

   A driver believes nothing that a device says. A number that comes from one
   (a length, an index, an address) is checked before it is used, and what
   cannot be right is refused, and counted here if no working device would
   say it. What somebody else may have sent through the device (a frame from the
   network, a USB stick's descriptors) is refused too, but it is no fault of
   the device's, and must not be counted: strangers could get it switched off.

   docs/hardware.md, "Devices are not trusted". */

struct device_guard;

struct dma_space;

/* `driver` is going to use the device: before it is switched on. From here on it
   reaches the memory it is given (dma.h) and, with an IOMMU, no other; without
   `dma` it can be given none. NULL if that cannot be; then leave the device alone.
   driver.c does this for each driver. */
struct device_guard *guard_add(const struct pci_device *pci, const char *driver, bool dma);

/* The driver is done with the device. The guard stays, for the next driver: with
   its strikes, and cut off if it was. */
void guard_release(struct device_guard *g);

/* The device did what no working one does. `what` goes after its name:
   "finished a request that nobody made". From anywhere, interrupts too. Too
   many in a minute, and the device is cut off. */
void guard_strike(struct device_guard *g, const char *what);

/* Cut the device off, for good: at once it reaches no memory and sends no
   interrupts any more (guard_cut may be called from anywhere). Then a thread
   calls the driver's `lost`, if it gave one, which ends what the driver was
   waiting for, and has the rest of the kernel go on without the device. That
   may sleep. Until then the driver only sees a device that does not answer. */
void guard_cut(struct device_guard *g, const char *why);
void guard_on_cut(struct device_guard *g, void (*lost)(void *context), void *context);
bool guard_is_cut(const struct device_guard *g);

/* The guard of the device there, NULL if no driver uses it. */
struct device_guard *guard_at(uint8_t bus, uint8_t device, uint8_t function);

/* Start that thread. */
void guard_init(void);

uint32_t guard_strikes(const struct device_guard *g);
const char *guard_driver(const struct device_guard *g);

/* For iommu.c: what the device can reach (NULL: there is no IOMMU in front of
   it), and the other way round. */
struct dma_space *guard_space(const struct device_guard *g);
struct device_guard *guard_of_space(const struct dma_space *s);

/* For dma.h: may it be given memory at all? And the memory that it has from
   dma_alloc, piece by piece. */
bool guard_dma(const struct device_guard *g);
bool guard_note(struct device_guard *g, uint64_t phys, uint64_t pages);     /* false: out of memory */
bool guard_forget(struct device_guard *g, uint64_t phys, uint64_t pages);   /* false: that is not its */
bool guard_any_noted(struct device_guard *g, uint64_t *phys, uint64_t *pages);

/* The `drivers` command. */
void guard_list(void);
