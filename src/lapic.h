#pragma once
#include <stdint.h>

/* Interrupt vectors that come from the local APIC, not the PIC. */
#define LAPIC_TIMER_VECTOR 48     /* each CPU's own timer                    */
#define IPI_VECTOR         49     /* "a message from another CPU"            */
#define CALL_VECTOR        50     /* "run this function for me" (step 38)    */
#define MSI_VECTOR         51     /* the edu card's MSI (step 42)            */
#define MSIX_VECTOR_FIRST  52     /* 52-55: the e1000e's four queues (step 42) */
#define MSI_POOL_FIRST     56     /* 56-87: drivers' own interrupts (msi.h)  */
#define SPURIOUS_VECTOR    255    /* a cancelled interrupt: ignore it        */

/* Map the local APIC and let PIC interrupts through on this CPU (the BSP). */
void lapic_init_bsp(void);

/* Switch on the local APIC of the CPU running this. */
void lapic_enable(void);

/* Stop taking PIC interrupts on LINT0 (the I/O APIC is used instead). */
void lapic_mask_lint0(void);

/* Tell this CPU's local APIC that we have handled its interrupt. */
void lapic_eoi(void);

/* Measure the local APIC timer and the TSC against the HPET or the ACPI
   PM timer (or, with neither, the PIT; BSP, interrupts on), then start
   it on this CPU. */
void lapic_timer_init(void);

/* Print the TSC's and the timer's measured rates (`clocks`). */
void lapic_timer_list(void);

/* Start this CPU's local APIC timer at 100 Hz (after lapic_timer_init). */
void lapic_timer_start(void);

/* Tickless idle: stop this CPU's timer, or start it again (interrupts off). */
void lapic_timer_stop(void);
/* Arm this CPU's timer for its next tick or sleeper (interrupts off). */
void lapic_timer_arm(void);
void lapic_timer_resume(void);

/* Called for LAPIC_TIMER_VECTOR. */
void lapic_timer_tick(void);

/* Send interrupt `vector` to the CPU whose local APIC ID is `lapic_id`. */
void lapic_send_ipi(uint32_t lapic_id, uint8_t vector);

/* Send a non-maskable interrupt to one CPU (step 45). */
void lapic_send_nmi(uint32_t lapic_id);

/* The same for a panic, with interrupts off: it does not wait forever for a
   local APIC that is busy, or not there. */
void lapic_send_nmi_now(uint32_t lapic_id);

/* Called for IPI_VECTOR. */
void ipi_received(void);
