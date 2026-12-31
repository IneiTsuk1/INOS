#pragma once
#include <stdint.h>

/* Graphics cards take floating point numbers, and the kernel does not use the FPU. But all that
   it needs are fractions of whole numbers, whose bits this works out. */

#define FLOAT_ONE 0x3F800000u
#define FLOAT_HALF 0x3F000000u

/* The bits of the floating point number over / under. */
static inline uint32_t ratio(int64_t over, uint32_t under) {
    if (over == 0) return 0;
    uint32_t sign = over < 0 ? 1u << 31 : 0;
    uint64_t n = over < 0 ? (uint64_t)-over : (uint64_t)over, q;
    int exponent = 0;
    while (n < (uint64_t)under << 24) { n <<= 1; exponent--; }
    q = n / under;
    while (q >= 1u << 24) { q >>= 1; exponent++; }      /* 24 bits: the first one is not written */
    return sign | (uint32_t)(exponent + 23 + 127) << 23 | ((uint32_t)q & 0x7FFFFF);
}

/* Four numbers from 0 to 1: red, green, blue, alpha. */
static inline void split_colour(uint32_t colour, uint32_t *to) {
    to[0] = ratio(colour >> 16 & 255, 255);
    to[1] = ratio(colour >> 8 & 255, 255);
    to[2] = ratio(colour & 255, 255);
    to[3] = ratio(colour >> 24, 255);
}
