/* Capabilities: what root may do, one by one (CAP_ bits, inos/abi.h;
   docs/security.md). A program that starts as root and needs little of it
   should say so first thing, with caps_limit: then a mistake in it is worth
   that little to whoever finds it. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "inos/abi.h"

/* What this program may do now. */
int caps_now(void);

/* Never again have any but `caps`, nor may what this program starts. Gives
   what is left, so caps_limit(CAP_ALL) only asks. */
int caps_limit(int caps);

/* Still have `caps` after setuid to someone who is not root. -1 with EPERM
   for one that we do not have ourselves. */
int caps_keep(int caps);

/* "files,network" for a set, or "none" or "all"; and the other way round
   (false for a name that does not exist). */
void caps_text(int caps, char *out, size_t size);
bool caps_from_text(const char *text, int *caps);
