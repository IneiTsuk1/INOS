#include "pci.h"
#include "io.h"
#include "print.h"
#include "memory.h"
#include "vmm.h"

/* Configuration space is reached through two I/O ports: write the address
   of the register you want to 0xCF8, then read or write it at 0xCFC. */
#define PCI_CONFIG_ADDRESS 0xCF8
#define PCI_CONFIG_DATA    0xCFC

#define MAX_DEVICES 64
static struct pci_device devices[MAX_DEVICES];
static int device_count;

static uint32_t config_address(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset) {
    return (1u << 31)                   /* enable bit: "this is a config access" */
         | ((uint32_t)bus << 16)
         | ((uint32_t)(device & 31) << 11)
         | ((uint32_t)(function & 7) << 8)
         | (offset & 0xFC);             /* registers are read 4 bytes at a time */
}

uint32_t pci_read32(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset) {
    outl(PCI_CONFIG_ADDRESS, config_address(bus, device, function, offset));
    return inl(PCI_CONFIG_DATA);
}

void pci_write32(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset, uint32_t value) {
    outl(PCI_CONFIG_ADDRESS, config_address(bus, device, function, offset));
    outl(PCI_CONFIG_DATA, value);
}

/* Read the identity of one function and add it to the list. */
static void add_function(uint8_t bus, uint8_t device, uint8_t function) {
    uint32_t id = pci_read32(bus, device, function, 0x00);
    uint32_t class_reg = pci_read32(bus, device, function, 0x08);
    if (device_count == MAX_DEVICES) return;
    devices[device_count++] = (struct pci_device){
        .bus = bus, .device = device, .function = function,
        .vendor_id  = id & 0xFFFF,
        .device_id  = id >> 16,
        .class_code = class_reg >> 24,
        .subclass   = (class_reg >> 16) & 0xFF,
        .prog_if    = (class_reg >> 8) & 0xFF,
    };
}

int pci_scan(void) {
    device_count = 0;
    for (int bus = 0; bus < 256; bus++) {
        for (int device = 0; device < 32; device++) {
            /* Vendor ID 0xFFFF means "nothing here". */
            if ((pci_read32(bus, device, 0, 0x00) & 0xFFFF) == 0xFFFF) continue;
            add_function(bus, device, 0);

            /* Bit 7 of the header type says the device has functions 1-7 too. */
            uint8_t header_type = (pci_read32(bus, device, 0, 0x0C) >> 16) & 0xFF;
            if (!(header_type & 0x80)) continue;
            for (int function = 1; function < 8; function++) {
                if ((pci_read32(bus, device, function, 0x00) & 0xFFFF) == 0xFFFF) continue;
                add_function(bus, device, function);
            }
        }
    }
    return device_count;
}

/* A readable name for the most common classes and subclasses. */
static const char *class_name(uint8_t class_code, uint8_t subclass) {
    switch (class_code) {
    case 0x01:
        switch (subclass) {
        case 0x01: return "IDE controller";
        case 0x06: return "SATA controller";
        case 0x08: return "NVMe controller";
        default:   return "Storage controller";
        }
    case 0x02: return "Network controller";
    case 0x03: return "Display controller";
    case 0x04: return "Multimedia controller";
    case 0x05: return "Memory controller";
    case 0x06:
        switch (subclass) {
        case 0x00: return "Host bridge";
        case 0x01: return "ISA bridge";
        case 0x04: return "PCI-to-PCI bridge";
        default:   return "Bridge";
        }
    case 0x0C:
        switch (subclass) {
        case 0x03: return "USB controller";
        case 0x05: return "SMBus controller";
        default:   return "Serial bus controller";
        }
    default:   return "Other device";
    }
}

void pci_list(void) {
    for (int i = 0; i < device_count; i++) {
        struct pci_device *d = &devices[i];
        kprintf("%02x:%02x.%u  %04x:%04x  class %02x.%02x.%02x  %s\n",
                d->bus, d->device, d->function, d->vendor_id, d->device_id,
                d->class_code, d->subclass, d->prog_if,
                class_name(d->class_code, d->subclass));
    }
}

bool pci_find(uint8_t class_code, uint8_t subclass, struct pci_device *out) {
    for (int i = 0; i < device_count; i++) {
        if (devices[i].class_code == class_code && devices[i].subclass == subclass) {
            *out = devices[i];
            return true;
        }
    }
    return false;
}

bool pci_find_id(uint16_t vendor_id, uint16_t device_id, struct pci_device *out) {
    for (int i = 0; i < device_count; i++) {
        if (devices[i].vendor_id == vendor_id && devices[i].device_id == device_id) {
            *out = devices[i];
            return true;
        }
    }
    return false;
}

#define PCI_STATUS_HAS_CAPABILITIES (1u << 20)  /* bit 4 of the status register at 0x06 */
#define PCI_CAPABILITIES_POINTER    0x34

uint8_t pci_find_capability(const struct pci_device *d, uint8_t id) {
    if (!(pci_read32(d->bus, d->device, d->function, 0x04) & PCI_STATUS_HAS_CAPABILITIES)) {
        return 0;
    }
    /* A linked list in configuration space: each capability starts with
       its ID byte and the offset of the next one (0 ends the list). */
    uint8_t at = pci_read32(d->bus, d->device, d->function, PCI_CAPABILITIES_POINTER) & 0xFC;
    for (int guard = 0; at != 0 && guard < 48; guard++) {
        uint32_t header = pci_read32(d->bus, d->device, d->function, at);
        if ((header & 0xFF) == id) return at;
        at = (header >> 8) & 0xFC;
    }
    return 0;
}

uint64_t pci_bar_address(const struct pci_device *d, int n) {
    uint8_t offset = 0x10 + 4 * n;
    uint32_t bar = pci_read32(d->bus, d->device, d->function, offset);
    if (bar & 1) return 0;                          /* an I/O port BAR */
    uint64_t address = bar & ~0xFull;
    if (((bar >> 1) & 3) == 2) {                    /* 64-bit: the next BAR is the top half */
        address |= (uint64_t)pci_read32(d->bus, d->device, d->function, offset + 4) << 32;
    }
    return address;
}

void pci_enable(const struct pci_device *d) {
    uint32_t command = pci_read32(d->bus, d->device, d->function, 0x04);
    /* bit 0: I/O ports, bit 1: memory BARs, bit 2: bus master (DMA) */
    pci_write32(d->bus, d->device, d->function, 0x04, (command & 0xFFFF) | 0x7);
}

void *pci_map_mmio(uint64_t phys, uint64_t size) {
    if (phys == 0 || size == 0) return NULL;
    for (uint64_t page = phys & ~0xFFFull; page < phys + size; page += PAGE_SIZE) {
        uint64_t virt = page + hhdm_offset;
        if (vmm_translate(virt) == page) continue;          /* mapped already */
        if (!vmm_map(virt, page, PTE_WRITABLE | PTE_NO_CACHE | PTE_NO_EXECUTE)) return NULL;
    }
    return (void *)(phys + hhdm_offset);
}

uint16_t pci_bar_port(const struct pci_device *d, int n) {
    uint32_t bar = pci_read32(d->bus, d->device, d->function, 0x10 + 4 * n);
    return (bar & 1) ? (uint16_t)(bar & 0xFFFC) : 0;
}

bool pci_find_nth(uint8_t class_code, uint8_t subclass, uint8_t prog_if, int index,
                  struct pci_device *out) {
    for (int i = 0; i < device_count; i++) {
        if (devices[i].class_code == class_code && devices[i].subclass == subclass &&
            devices[i].prog_if == prog_if && index-- == 0) {
            *out = devices[i];
            return true;
        }
    }
    return false;
}
