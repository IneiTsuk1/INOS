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

/* `driver` is going to use the device: before pci_enable. From here on it
   reaches the memory it is given (dma.h) and, with an IOMMU, no other. NULL if
   that cannot be; then leave the device alone. The same device again gives the
   same guard. */
struct device_guard *guard_add(const struct pci_device *pci, const char *driver);

/* The device did what no working one does. `what` goes after its name:
   "finished a request that nobody made". From anywhere, interrupts too. */
void guard_strike(struct device_guard *g, const char *what);

uint32_t guard_strikes(const struct device_guard *g);
const char *guard_driver(const struct device_guard *g);

/* For iommu.c: what the device can reach (NULL: there is no IOMMU in front of
   it), and the other way round. */
struct dma_space *guard_space(const struct device_guard *g);
struct device_guard *guard_of_space(const struct dma_space *s);

/* The `drivers` command. */
void guard_list(void);
