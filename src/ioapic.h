#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Find the I/O APIC in the ACPI MADT and map it. False if there is none. */
bool ioapic_init(void);

/* Send ISA interrupt `irq` (0-15) as `vector` to the CPU whose local APIC
   ID is `lapic_id`, and unmask it. Follows the MADT's overrides (on PCs,
   IRQ 0 is usually wired to input 2). */
void ioapic_route(uint8_t irq, uint8_t vector, uint32_t lapic_id);

/* The I/O APIC input that ISA `irq` arrives on, after overrides. */
uint32_t ioapic_gsi_for(uint8_t irq);
