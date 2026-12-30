/* The ChaCha20 block function (RFC 8439, 2.3), for the kernel's random
   numbers (random.c). */
#pragma once
#include <stdint.h>

#define CHACHA_KEY   32
#define CHACHA_NONCE 12
#define CHACHA_BLOCK 64

void chacha20_block(const uint8_t key[CHACHA_KEY], uint32_t counter, const uint8_t nonce[CHACHA_NONCE],
                    uint8_t out[CHACHA_BLOCK]);
