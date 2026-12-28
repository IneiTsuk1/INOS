#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "pci.h"

/* An IOMMU is for devices what the page tables are for programs: every address
   a device uses goes through a table of its own, and what is not in there it
   cannot reach. Drivers use dma.h. This is the part between that and the
   hardware (vtd.c for Intel's; one for AMD's would offer the same calls).

   "iommu=off" on the kernel's command line leaves it off. */

/* What one device can reach (or several, where the hardware cannot tell them
   apart: those behind an old PCI bridge). */
struct dma_space;

struct iommu_ops {
    const char *name;
    /* The device's space, made if need be. False if there is no memory for it.
       True with *out NULL: no IOMMU is in front of this device. */
    bool (*space)(const struct pci_device *pci, struct dma_space **out);
    bool (*allow)(struct dma_space *s, uint64_t phys, uint64_t pages, bool device_writes);
    void (*forbid)(struct dma_space *s, uint64_t phys, uint64_t pages);
    void (*flush)(struct dma_space *s);
    void (*cut)(struct dma_space *s);       /* it reaches nothing any more, at once */
    void (*list)(void);
};

/* After pci_scan and before any driver. From then on a device that has no
   driver reaches nothing. */
void iommu_init(void);
bool iommu_on(void);

/* For devguard.c. */
bool iommu_space(const struct pci_device *pci, struct dma_space **out);
void iommu_cut(struct dma_space *s);

/* The `iommu` command. */
void iommu_list(void);

/* vtd.c: find Intel's and switch them on. NULL if there are none. */
const struct iommu_ops *vtd_init(void);
