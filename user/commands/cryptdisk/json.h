/* Just enough JSON to read what a LUKS2 disk says about itself. A value is a pointer to
   its first character, in a text that json_check has gone through. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Is all of `text` one value, and nothing after it but spaces? */
bool json_check(const char *text);

/* The value called `name` in an object, or NULL. (Not for names with a \ in them.) */
const char *json_get(const char *object, const char *name);

/* Go through an object: `at` is NULL at first. The next value, or NULL; `name` gets
   what it is called, "" if that does not fit. The same for an array, without `name`. */
const char *json_next(const char *whole, const char *at, char *name, size_t size);

/* A string without \ in it, or a number, in quotes or not. False if it is none. */
bool json_text(const char *value, char *out, size_t size);
bool json_number(const char *value, uint64_t *out);
