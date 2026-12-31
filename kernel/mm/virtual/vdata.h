#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The time page (struct inos_vdata in include/inos/abi.h): one frame,
   mapped read-only into every program at INOS_VDATA_ADDRESS, so that the
   C library reads CLOCK_MONOTONIC and CLOCK_REALTIME without a system
   call. It lives for ever: each mapping holds a reference to the frame,
   and the kernel keeps one more. */

/* Make the page. Once the TSC rate is measured (lapic_timer_init). */
void vdata_init(void);

/* Map the page into a new address space. False only if a page table
   could not be made (no memory). */
bool vdata_map(uint64_t space);

/* CLOCK_REALTIME - CLOCK_MONOTONIC, in nanoseconds, as the page has it,
   so that the kernel's clocks agree with the library's. False before
   vdata_init (or without a TSC rate). */
bool vdata_realtime_offset(int64_t *offset);
