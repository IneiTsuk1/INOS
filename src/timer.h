#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Start the timer interrupt, `hz` times per second. */
void timer_init(uint32_t hz);

/* How many timer interrupts have happened since timer_init. */
uint64_t timer_ticks(void);

/* Does the timer interrupt come at all? If not, timer_ticks counts by the TSC
   from now on. Once, when the TSC's rate is known. */
void timer_check(void);

/* From CPU 0's own timer: does what the timer interrupt does, if that never comes. */
void timer_poll(void);
bool timer_missing(void);

/* Wait at least `ms` milliseconds, sleeping the CPU in between ticks. */
void timer_sleep(uint64_t ms);
