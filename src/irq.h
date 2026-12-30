#pragma once
#include <stdint.h>
#include <stdbool.h>

/* A function that handles one hardware interrupt line (IRQ 0-15). */
typedef void (*irq_handler)(void);

/* Set up the interrupt controllers. All IRQs start masked (switched off). */
void irq_init(void);

/* Run `handler` whenever IRQ `irq` fires, and unmask that IRQ. False, and nothing
   changes, if somebody else has it: these lines are not shared. */
bool irq_register(uint8_t irq, irq_handler handler);

/* Called from interrupt_dispatch for vectors 32-47. */
void irq_dispatch(uint8_t irq);

/* Send IRQ `irq` to CPU number `cpu` from now on (I/O APIC only, step 37). */
bool irq_route(uint8_t irq, int cpu);

/* Print where each IRQ in use goes, and how often it came. */
void irq_list(void);

/* For the balancer (step 43): does IRQ `irq` have a handler and go through
   the I/O APIC, how often has it come, and which CPU does it go to? */
bool irq_balanceable(uint8_t irq);
uint64_t irq_count(uint8_t irq);
int irq_target(uint8_t irq);
