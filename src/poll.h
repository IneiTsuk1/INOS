#pragma once
#include <stdbool.h>
#include <stdint.h>

/* poll's wake-ups. A thread in poll can wait for only one thing, but its
   descriptors are many: so it waits on one channel for all of them, and
   anything that may make a descriptor ready (a pipe read or write or
   close) calls poll_notify, which wakes every poll so it looks again.
   Things that have no hook (sockets, the keyboard) are looked at again
   every 10 ms, as their own read calls do. */

/* Something may have become ready. Never sleeps. */
void poll_notify(void);

/* The channel's count now: give it to poll_wait, so that a notify that
   comes after this (while the caller looks at its descriptors) is not
   missed. */
uint64_t poll_generation(void);

/* Wait until a notify after `generation`, a signal, or `ns` nanoseconds.
   False if a signal ended it. */
bool poll_wait(uint64_t generation, uint64_t ns);
