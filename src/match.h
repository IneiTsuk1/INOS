#pragma once
#include <stdbool.h>

/* Does `text` fit `pattern`? In the pattern, '*' stands for any run of
   characters (even none) and '?' for exactly one; everything else must be
   the same. "file-*.txt" fits "file-001.txt" but not "file-001.md". */
bool wildcard_match(const char *pattern, const char *text);

/* Does the pattern use '*' or '?' at all? */
bool has_wildcards(const char *pattern);
