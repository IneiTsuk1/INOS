#pragma once
#include <stdint.h>

/* A random 64-bit number (step 41): from the CPU's RDRAND instruction if
   it has one, else a weak one made from the time-stamp counter. */
uint64_t random_u64(void);
