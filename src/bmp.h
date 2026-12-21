#pragma once
#include <stddef.h>
#include <stdint.h>
#include "gfx.h"

/* Turn the bytes of a .bmp file into a canvas of 0xAARRGGBB pixels, from
   kmalloc (kfree out->pixels when done). Reads 24-bit files, and 32-bit
   ones with or without an alpha channel; a pixel with no alpha is opaque
   (alpha 255). Returns NULL, or what is wrong with the file. */
const char *bmp_load(const uint8_t *file, size_t size, struct canvas *out);

/* The same, reading the file at `path` first (step 55). */
const char *bmp_load_file(const char *path, struct canvas *out);
