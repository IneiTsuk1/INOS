#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "idt.h"

/* A sampling profiler for the kernel (the prof command).

   While it runs, every CPU's local APIC timer goes 10 times faster
   (1000 Hz), and each of its interrupts notes where that CPU was: in the
   kernel (the address, later turned into a function name with ksyms), in
   a user program (counted by program name), or idle. The scheduler still
   sees 100 ticks a second: lapic.c passes only every 10th one on. */

#define PROFILE_SPEEDUP 10

void profile_start(void);           /* forget old samples and start */
void profile_stop(void);
bool profile_running(void);

/* Called from the local APIC timer interrupt, on every CPU. */
void profile_tick(const struct interrupt_frame *frame);

/* Print the `top` busiest kernel functions, and the totals. */
void profile_report(int top);
