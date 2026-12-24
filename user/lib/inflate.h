/* Unpacking what zlib packed (RFC 1950 and 1951), as in PNG files. */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* Unpack `in` into `out`, which must be filled exactly. False if `in` is
   damaged, or has more or less than `room` bytes in it. */
bool zlib_unpack(const uint8_t *in, size_t length, uint8_t *out, size_t room);
