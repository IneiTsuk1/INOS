#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Reference clocks (item 49): counters that run at a rate the firmware
   states, used to measure the TSC and the local APIC timer at boot. The
   PIT is one too, but we only see it through its 100 Hz interrupt, so it
   can only measure to within a tick. Better ones, when ACPI lists them:

     HPET           the high precision event timer: a memory-mapped
                    counter, usually 10-100 MHz (QEMU: 100 MHz)
     ACPI PM timer  a 24- or 32-bit counter at 3.579545 MHz, read from
                    an I/O port; every ACPI PC has one

   We use the first one found, in that order. */

/* Find the HPET and the PM timer (after vmm_init: they are mapped and
   read through ACPI tables). Switches the HPET's counter on. */
void refclock_init(void);

/* The clock the others are measured against: "HPET", "ACPI PM timer",
   or NULL if there is neither (then the PIT is used). */
const char *refclock_name(void);

/* Its rate, in counts per second. */
uint64_t refclock_hz(void);

/* Its count now, widened to 64 bits (a narrower counter's wrap-arounds
   are added up, so call it at least once per wrap: 4.6 s for a 24-bit PM
   timer). Only one CPU at a time. */
uint64_t refclock_read(void);

/* What was found, for the `clocks` command. */
void refclock_list(void);
