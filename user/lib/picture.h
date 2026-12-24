/* Picture files: BMP (canvas.h) and PNG. What is in them may come from
   anywhere, so every number is checked first. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "canvas.h"

#define PICTURE_MAX_SIDE 4096           /* pixels */
#define PICTURE_MAX_FILE (96 * 1024 * 1024)

/* Make a picture of a file's bytes: *out has pixels from malloc, with alpha.
   NULL, or what is wrong with it. */
const char *picture_decode(const uint8_t *file, size_t size, struct canvas *out);
const char *picture_load(const char *path, struct canvas *out);
/* Does this name end as a picture's that we can show? */
bool picture_name(const char *name);

/* The kinds. */
const char *bmp_decode(const uint8_t *file, size_t size, struct canvas *out);
const char *png_decode(const uint8_t *file, size_t size, struct canvas *out);
