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

/* Find the first function with this class and subclass. Returns false if none. */
bool pci_find(uint8_t class_code, uint8_t subclass, struct pci_device *out);

/* Find the first function with this vendor and device ID (step 42). */
bool pci_find_id(uint16_t vendor_id, uint16_t device_id, struct pci_device *out);

/* The offset of the device's capability with this ID in its configuration
   space, or 0 if it has none (step 42). 0x05 is MSI, 0x11 is MSI-X. */
uint8_t pci_find_capability(const struct pci_device *d, uint8_t id);

/* The memory address in BAR n (0-5), or 0 if it is not a memory BAR. */
uint64_t pci_bar_address(const struct pci_device *d, int n);
