#pragma once
#include <stdint.h>
#include <stdbool.h>

/* One PCI function, and the facts we read from its configuration space. */
struct pci_device {
    uint8_t bus, device, function;
    uint16_t vendor_id, device_id;
    uint8_t class_code, subclass, prog_if;
};

/* Read and write the configuration space of one function. `offset` is in bytes. */
uint32_t pci_read32(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset);
void pci_write32(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset, uint32_t value);

/* Scan every bus and remember each function found. Returns how many. */
int pci_scan(void);

/* Print one line per function found by pci_scan. */
void pci_list(void);

/* The same with what the firmware gave each one: its addresses, and for the
   screen and USB all 256 bytes of its configuration space. */
void pci_list_details(void);

/* The `index`-th function that pci_scan found. False after the last. */
bool pci_nth(int index, struct pci_device *out);

/* The bridge that has `bus` right behind it. False if it is behind none. */
bool pci_bridge_to(uint8_t bus, struct pci_device *out);

/* The offset of the device's capability with this ID in its configuration
   space, or 0 if it has none (step 42). 0x05 is MSI, 0x11 is MSI-X. */
uint8_t pci_find_capability(const struct pci_device *d, uint8_t id);

/* The memory address in BAR n (0-5), or 0 if it is not a memory BAR, and how
   many bytes of registers the device says are there. Asking for the size
   switches them off for a moment: only before the device is in use. */
uint64_t pci_bar_address(const struct pci_device *d, int n);
uint64_t pci_bar_size(const struct pci_device *d, int n);

/* Switch on these, and off the others of the three, with interrupts left as they
   are. Drivers call device_enable (driver.h). */
#define PCI_PORTS      (1u << 0)        /* its I/O ports */
#define PCI_MEMORY     (1u << 1)        /* its memory BARs */
#define PCI_BUS_MASTER (1u << 2)        /* it may read and write memory: DMA, and MSIs */
void pci_enable(const struct pci_device *d, uint32_t what);

/* From now on the device reaches no memory: no DMA, and no MSIs either. */
void pci_disable(const struct pci_device *d);

/* Map `size` bytes of device memory at physical `phys`, uncached, and return
   where the kernel sees it; NULL on failure, or if memory is there. For an
   address from a BAR use pci_map_bar. */
void *pci_map_mmio(uint64_t phys, uint64_t size);

/* Map `size` bytes of memory BAR n, from `offset` on, uncached, and return
   where the kernel sees them. NULL if the BAR does not have them all: where
   they are is often the device's own word, and past the end of its registers
   are another device's. */
void *pci_map_bar(const struct pci_device *d, int n, uint64_t offset, uint64_t size);

/* The I/O port base in BAR n, or 0 if it is not an I/O BAR. */
uint16_t pci_bar_port(const struct pci_device *d, int n);
