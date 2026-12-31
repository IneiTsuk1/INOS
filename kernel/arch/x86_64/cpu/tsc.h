#pragma once
#include <stdint.h>

/* The CPU's time stamp counter: it counts at a steady rate (on any CPU
   from the last 15 years), so the difference of two readings is a time.
   lapic_timer_init measures the rate against the PIT at boot. */

static inline uint64_t tsc_now(void) {
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

/* Time stamp counter ticks per millisecond (0 until measured). */
extern uint64_t tsc_per_ms;

/* A time in nanoseconds as TSC ticks, without overflow for long ones. */
static inline uint64_t ns_to_tsc(uint64_t ns) {
    return ns / 1000000 * tsc_per_ms + ns % 1000000 * tsc_per_ms / 1000000;
}

/* And back. */
static inline uint64_t tsc_to_ns(uint64_t ticks) {
    return tsc_per_ms ? ticks / tsc_per_ms * 1000000 + ticks % tsc_per_ms * 1000000 / tsc_per_ms : 0;
}

/* A TSC difference in microseconds. */
static inline uint64_t tsc_to_us(uint64_t ticks) {
    return tsc_per_ms ? ticks * 1000 / tsc_per_ms : 0;
}
