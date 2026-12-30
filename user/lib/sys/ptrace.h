/* ptrace: how a debugger (/bin/debug) watches another program and controls it.
   The requests and structures are in inos/abi.h, the rules in docs/debugger.md. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "sys/types.h"
#include "inos/abi.h"

/* `data` is a number for some requests (a signal), a pointer for others. The
   result is 0 or more, or -1 with errno. */
long ptrace(int request, pid_t id, uint64_t address, uint64_t data, size_t length);
