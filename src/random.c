#include <stdbool.h>
#include "random.h"
#include "cpu_features.h"

uint64_t random_u64(void) {
    if (cpu_on.rdrand) {
        for (int i = 0; i < 10; i++) {          /* it can fail for a moment */
            uint64_t value;
            bool ok;
            __asm__ volatile ("rdrand %0" : "=r"(value), "=@ccc"(ok));
            if (ok) return value;
        }
    }
    /* Weak: someone who knows roughly when we asked can guess it. */
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return (((uint64_t)high << 32) | low) * 0x9E3779B97F4A7C15ull;
}
