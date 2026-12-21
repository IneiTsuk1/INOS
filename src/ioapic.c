#include <stddef.h>
#include "ioapic.h"
#include "acpi.h"
#include "memory.h"
#include "vmm.h"
#include "print.h"
#include "lock.h"

/* MADT entries we use. Each starts with a type byte and a length byte. */
#define MADT_IO_APIC  1
#define MADT_OVERRIDE 2

struct __attribute__((packed)) madt {
    struct acpi_header header;  /* signature "APIC" */
    uint32_t lapic_address;
    uint32_t flags;             /* bit 0: there are also two 8259 PICs */
    uint8_t entries[];
};

struct __attribute__((packed)) madt_io_apic {
    uint8_t type, length;
    uint8_t id;
    uint8_t reserved;
    uint32_t address;           /* physical address of its registers    */
    uint32_t gsi_base;          /* the first interrupt input it handles */
};

struct __attribute__((packed)) madt_override {
    uint8_t type, length;
    uint8_t bus;                /* 0: ISA                               */
    uint8_t source;             /* the ISA IRQ number                   */
    uint32_t gsi;               /* the I/O APIC input it really uses    */
    uint16_t flags;             /* polarity (bits 0-1), trigger (2-3)   */
};

/* The I/O APIC has just two registers: write a register number to
   IOREGSEL, then read or write its value through IOWIN. */
#define IOREGSEL 0x00
#define IOWIN    0x10
#define IOAPIC_VERSION 0x01      /* bits 16-23: the last input number */
#define IOAPIC_REDIRECT 0x10     /* input n: registers 0x10 + 2n (low), 0x11 + 2n (high) */

#define REDIRECT_ACTIVE_LOW (1u << 13)
#define REDIRECT_LEVEL      (1u << 15)
#define REDIRECT_MASKED     (1u << 16)

static volatile uint32_t *ioapic;
static uint32_t gsi_base, inputs;
static struct lock ioapic_lock;      /* the select-then-access pair must not be split */

/* For each ISA IRQ: its input (GSI) and the flags from an override. */
static uint32_t irq_gsi[16];
static uint16_t irq_flags[16];

static uint32_t ioapic_read(uint32_t reg) {
    ioapic[IOREGSEL / 4] = reg;
    return ioapic[IOWIN / 4];
}

static void ioapic_write(uint32_t reg, uint32_t value) {
    ioapic[IOREGSEL / 4] = reg;
    ioapic[IOWIN / 4] = value;
}

bool ioapic_init(void) {
    const struct madt *madt = (const struct madt *)acpi_find_table("APIC");
    if (madt == NULL) return false;

    for (int irq = 0; irq < 16; irq++) irq_gsi[irq] = irq;   /* unless overridden */
    uint64_t io_apic_phys = 0;
    const uint8_t *p = madt->entries;
    const uint8_t *end = (const uint8_t *)madt + madt->header.length;
    while (p + 2 <= end && p[1] >= 2) {
        if (p[0] == MADT_IO_APIC && io_apic_phys == 0) {     /* the first one is enough here */
            const struct madt_io_apic *e = (const void *)p;
            io_apic_phys = e->address;
            gsi_base = e->gsi_base;
        } else if (p[0] == MADT_OVERRIDE) {
            const struct madt_override *e = (const void *)p;
            if (e->bus == 0 && e->source < 16) {
                irq_gsi[e->source] = e->gsi;
                irq_flags[e->source] = e->flags;
                kprintf("I/O APIC: IRQ %u arrives on input %u\n", e->source, e->gsi);
            }
        }
        p += p[1];
    }
    if (io_apic_phys == 0) return false;

    uint64_t virt = io_apic_phys + hhdm_offset;
    if (!vmm_map(virt, io_apic_phys, PTE_WRITABLE | PTE_NO_CACHE | PTE_NO_EXECUTE)) {
        kprintf("IOAPIC: out of memory for page tables\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ioapic = (volatile uint32_t *)virt;
    inputs = ((ioapic_read(IOAPIC_VERSION) >> 16) & 0xFF) + 1;

    /* Start with every input masked; ioapic_route switches them on. */
    for (uint32_t i = 0; i < inputs; i++) {
        ioapic_write(IOAPIC_REDIRECT + 2 * i, REDIRECT_MASKED);
        ioapic_write(IOAPIC_REDIRECT + 2 * i + 1, 0);
    }
    kprintf("I/O APIC: at %p, %u inputs from %u\n", (void *)io_apic_phys, inputs, gsi_base);
    return true;
}

uint32_t ioapic_gsi_for(uint8_t irq) {
    return irq < 16 ? irq_gsi[irq] : irq;
}

void ioapic_route(uint8_t irq, uint8_t vector, uint32_t lapic_id) {
    uint32_t input = ioapic_gsi_for(irq) - gsi_base;
    if (ioapic == NULL || input >= inputs) return;
    /* ISA interrupts are edge triggered and active high, unless the
       override says otherwise (3 in a two-bit field means "low"/"level"). */
    uint32_t low = vector;                                /* fixed delivery, physical destination */
    if ((irq_flags[irq] & 3) == 3) low |= REDIRECT_ACTIVE_LOW;
    if (((irq_flags[irq] >> 2) & 3) == 3) low |= REDIRECT_LEVEL;
    lock_acquire(&ioapic_lock);
    ioapic_write(IOAPIC_REDIRECT + 2 * input + 1, lapic_id << 24);   /* destination: bits 56-63 */
    ioapic_write(IOAPIC_REDIRECT + 2 * input, low);                  /* unmasked */
    lock_release(&ioapic_lock);
}
