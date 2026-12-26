#pragma once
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

/* `driver` is going to use the device: before pci_enable. NULL if there is no
   room for one more; then leave the device alone. The same device again gives
   the same guard. */
struct device_guard *guard_add(const struct pci_device *pci, const char *driver);

/* The device did what no working one does. `what` goes after its name:
   "finished a request that nobody made". From anywhere, interrupts too. */
void guard_strike(struct device_guard *g, const char *what);

/* The `drivers` command. */
void guard_list(void);
