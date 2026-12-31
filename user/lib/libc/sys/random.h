#pragma once
#include "sys/types.h"
#include "inos/abi.h"           /* GRND_ */
ssize_t getrandom(void *buffer, size_t length, unsigned flags);
