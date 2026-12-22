/* UTF-8: a character is one to four bytes. Everything that shows or edits
   text goes through these, so a bad byte is one U+FFFD everywhere and
   never lets us read past the end of a string. */
#pragma once
#include <stddef.h>

#define UTF8_BAD 0xFFFD             /* shown for bytes that are not UTF-8 */

/* The character at *s, moving *s past it. 0 at the end of the string,
   where it stays. */
int utf8_next(const char **s);

/* Write one as UTF-8 (no '\0'): how many bytes. */
int utf8_put(char out[4], int character);

/* Byte positions of the characters next to `at` in `s`, for a cursor. */
size_t utf8_before(const char *s, size_t at);
size_t utf8_after(const char *s, size_t at);

/* How many characters are in the first `n` bytes. */
size_t utf8_count(const char *s, size_t n);
