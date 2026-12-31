#include "pci.h"
#include "io.h"
#include "lock.h"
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
static struct lock config_lock;         /* an address, then its data: nobody may come in between */

static uint32_t config_address(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset) {
    return (1u << 31)                   /* enable bit: "this is a config access" */
         | ((uint32_t)bus << 16)
         | ((uint32_t)(device & 31) << 11)
         | ((uint32_t)(function & 7) << 8)
         | (offset & 0xFC);             /* registers are read 4 bytes at a time */
}

uint32_t pci_read32(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset) {
    lock_acquire(&config_lock);
    outl(PCI_CONFIG_ADDRESS, config_address(bus, device, function, offset));
    uint32_t value = inl(PCI_CONFIG_DATA);
    lock_release(&config_lock);
    return value;
}

void pci_write32(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset, uint32_t value) {
    lock_acquire(&config_lock);
    outl(PCI_CONFIG_ADDRESS, config_address(bus, device, function, offset));
    outl(PCI_CONFIG_DATA, value);
    lock_release(&config_lock);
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

static void show_details(const struct pci_device *d) {
    uint32_t status = pci_read32(d->bus, d->device, d->function, 0x04);
    uint32_t revision = pci_read32(d->bus, d->device, d->function, 0x08) & 0xFF;
    uint32_t header = (pci_read32(d->bus, d->device, d->function, 0x0C) >> 16) & 0x7F;
    kprintf("%02x:%02x.%u  %04x:%04x  %s, revision %02x, command %04x, status %04x\n", d->bus, d->device,
            d->function, d->vendor_id, d->device_id, class_name(d->class_code, d->subclass), revision,
            status & 0xFFFF, status >> 16);
    if (header == 0) {
        uint32_t subsystem = pci_read32(d->bus, d->device, d->function, 0x2C);
        kprintf("    made by %04x:%04x\n", subsystem & 0xFFFF, subsystem >> 16);
    }
    for (int n = 0; n < (header == 0 ? 6 : header == 1 ? 2 : 0); n++) {
        uint32_t bar = pci_read32(d->bus, d->device, d->function, (uint8_t)(0x10 + 4 * n));
        if (bar) kprintf("    BAR %d: %08x\n", n, bar);
    }
    bool screen = d->class_code == 0x03, usb = d->class_code == 0x0C && d->subclass == 0x03;
    if (!screen && !usb) return;
    for (int at = 0; at < 256; at += 16) {
        kprintf("    %02x:", at);
        for (int i = 0; i < 16; i += 4) {
            kprintf(" %08x", pci_read32(d->bus, d->device, d->function, (uint8_t)(at + i)));
        }
        kprintf("\n");
    }
}

void pci_list_details(void) {
    for (int i = 0; i < device_count; i++) show_details(&devices[i]);
}

bool pci_nth(int index, struct pci_device *out) {
    if (index < 0 || index >= device_count) return false;
    *out = devices[index];
    return true;
}

bool pci_bridge_to(uint8_t bus, struct pci_device *out) {
    for (int i = 0; i < device_count; i++) {
        const struct pci_device *d = &devices[i];
        uint8_t header_type = (pci_read32(d->bus, d->device, d->function, 0x0C) >> 16) & 0x7F;
        if (header_type != 1) continue;                 /* no PCI-to-PCI bridge */
        if ((uint8_t)(pci_read32(d->bus, d->device, d->function, 0x18) >> 8) != bus) continue;
        *out = *d;
        return true;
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
    for (int guard = 0; at >= 0x40 && guard < 48; guard++) {     /* before 0x40 is the header */
        uint32_t header = pci_read32(d->bus, d->device, d->function, at);
        if ((header & 0xFF) == id) return at;
        at = (header >> 8) & 0xFC;
    }
    return 0;
}

#define BARS 6

static bool bar_is_64bit(uint32_t bar) { return ((bar >> 1) & 3) == 2; }

uint64_t pci_bar_address(const struct pci_device *d, int n) {
    if (n < 0 || n >= BARS) return 0;               /* an MSI-X table can say 6 or 7 */
    uint8_t offset = 0x10 + 4 * n;
    uint32_t bar = pci_read32(d->bus, d->device, d->function, offset);
    if (bar & 1) return 0;                          /* an I/O port BAR */
    uint64_t address = bar & ~0xFull;
    if (bar_is_64bit(bar)) {                        /* the next BAR is the top half */
        if (n == BARS - 1) return 0;
        address |= (uint64_t)pci_read32(d->bus, d->device, d->function, offset + 4) << 32;
    }
    return address;
}

/* Write ones to a BAR, and only the bits that the size leaves free stay. The
   device must not answer to that address meanwhile. */
uint64_t pci_bar_size(const struct pci_device *d, int n) {
    if (pci_bar_address(d, n) == 0) return 0;
    uint8_t offset = 0x10 + 4 * n;
    uint32_t command = pci_read32(d->bus, d->device, d->function, 0x04) & 0xFFFF;
    uint32_t low = pci_read32(d->bus, d->device, d->function, offset), high = 0;
    pci_write32(d->bus, d->device, d->function, 0x04, command & ~3u);
    pci_write32(d->bus, d->device, d->function, offset, 0xFFFFFFFF);
    uint64_t mask = pci_read32(d->bus, d->device, d->function, offset) & ~0xFull;
    if (bar_is_64bit(low)) {
        high = pci_read32(d->bus, d->device, d->function, offset + 4);
        pci_write32(d->bus, d->device, d->function, offset + 4, 0xFFFFFFFF);
        mask |= (uint64_t)pci_read32(d->bus, d->device, d->function, offset + 4) << 32;
        pci_write32(d->bus, d->device, d->function, offset + 4, high);
    } else {
        mask |= 0xFFFFFFFFull << 32;
    }
    pci_write32(d->bus, d->device, d->function, offset, low);
    pci_write32(d->bus, d->device, d->function, 0x04, command);
    return ~mask + 1;                               /* 0 if the device kept no bit at all */
}

void pci_enable(const struct pci_device *d, uint32_t what) {
    const uint32_t all = PCI_PORTS | PCI_MEMORY | PCI_BUS_MASTER;       /* as in the command register */
    uint32_t command = pci_read32(d->bus, d->device, d->function, 0x04) & 0xFFFF;
    pci_write32(d->bus, d->device, d->function, 0x04, (command & ~all) | (what & all));
}

void pci_disable(const struct pci_device *d) {
    uint32_t command = pci_read32(d->bus, d->device, d->function, 0x04);
    pci_write32(d->bus, d->device, d->function, 0x04, command & 0xFFFF & ~PCI_BUS_MASTER);
}

/* No PC has anything past 2^46 (64 TiB), and up to there the direct map runs into
   nothing else of the kernel's. */
#define PHYSICAL_END (1ull << 46)

void *pci_map_mmio(uint64_t phys, uint64_t size) {
    if (phys == 0 || size == 0 || phys >= PHYSICAL_END || size > PHYSICAL_END - phys) return NULL;
    for (uint64_t page = align_down(phys); page < phys + size; page += PAGE_SIZE) {
        uint64_t virt = page + hhdm_offset;
        if (vmm_translate(virt) == page) {
            if (vmm_caching(virt) == PTE_NO_CACHE) continue;    /* mapped already */
            /* Otherwise it is the boot loader's memory map that has it: RAM. */
            kprintf_error("PCI: no registers at %p: memory is there\n", (void *)page);
            return NULL;
        }
        if (!vmm_map(virt, page, PTE_WRITABLE | PTE_NO_CACHE | PTE_NO_EXECUTE)) return NULL;
    }
    return phys_to_virt(phys);
}

void *pci_map_bar(const struct pci_device *d, int n, uint64_t offset, uint64_t size) {
    uint64_t bar = pci_bar_address(d, n), whole = pci_bar_size(d, n);
    if (bar == 0) return NULL;
    if (offset > whole || size > whole - offset) {
        kprintf_error("PCI: %02x:%02x.%u: BAR %d has %lu bytes, not %lu at %lu: not used\n",
                      d->bus, d->device, d->function, n, whole, size, offset);
        return NULL;
    }
    return pci_map_mmio(bar + offset, size);
}

uint16_t pci_bar_port(const struct pci_device *d, int n) {
    uint32_t bar = pci_read32(d->bus, d->device, d->function, 0x10 + 4 * n);
    return (bar & 1) ? (uint16_t)(bar & 0xFFFC) : 0;
}
