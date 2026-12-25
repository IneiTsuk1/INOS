#pragma once
#include <stdint.h>
#include "inos/abi.h"           /* EFD_ */

typedef uint64_t eventfd_t;

/* A counter behind a descriptor, starting at `count`: write adds a uint64_t to
   it, and read gives it and sets it to 0 (EFD_SEMAPHORE: gives 1 and takes 1
   off), waiting while it is 0. poll works on it, so a thread can wake
   another that waits for descriptors. */
int eventfd(unsigned count, int flags);
int eventfd_read(int fd, eventfd_t *value);
int eventfd_write(int fd, eventfd_t value);
