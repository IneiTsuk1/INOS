#pragma once
#include <stdint.h>

/* Start the timer interrupt, `hz` times per second. */
void timer_init(uint32_t hz);

/* How many timer interrupts have happened since timer_init. */
uint64_t timer_ticks(void);

/* Wait at least `ms` milliseconds, sleeping the CPU in between ticks. */
void timer_sleep(uint64_t ms);
