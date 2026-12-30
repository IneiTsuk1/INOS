#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "devguard.h"

/* The memory that devices read and write by themselves (DMA). A driver says
   here what its device may reach. With an IOMMU (iommu.h) the hardware sees to
   it that the device reaches nothing else; without one, these only keep the
   books, and a device can reach everything.

   The address to give the device is the physical one, with an IOMMU too.
   Protection is per page: what else is in a page, the device can reach as well.

   All of these may be called with interrupts off. */

/* `pages` of zeroed memory that the device may read and write from now on, on
   a multiple of `alignment` bytes: rings, tables, buffers. Its owner is PAGE_DMA
   (pmm.h), so no program can have it in its address space. NULL if there is none. */
void *dma_alloc(struct device_guard *g, uint64_t pages, uint64_t alignment, uint64_t *phys);

/* Take it back, when the device is done with it: all of what one dma_alloc gave. */
void dma_free(struct device_guard *g, uint64_t phys, uint64_t pages);

/* Take back all that is left. If the device is not `quiet`, so that it may still
   write there, the memory is only put out of its reach and never used again.
   Returns how many pages that were. For driver.c. */
uint64_t dma_release(struct device_guard *g, bool quiet);

/* Let the device read (`device_writes`: and write) memory that is somebody
   else's, until dma_forbid. The same page may be allowed several times: it is
   out of reach again after as many dma_forbids. False if out of memory, or if
   the device was cut off; then nothing was allowed. */
bool dma_allow(struct device_guard *g, uint64_t phys, uint64_t bytes, bool device_writes);

/* No more of that. The device may still know the way until dma_flush, which
   makes it forget: only after that may the memory be used for something else.
   (Apart, because flushing is slow: once for all the pieces of a request.) */
void dma_forbid(struct device_guard *g, uint64_t phys, uint64_t bytes);
void dma_flush(struct device_guard *g);
