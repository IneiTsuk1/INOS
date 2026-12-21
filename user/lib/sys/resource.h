#pragma once
#include "sys/types.h"
#include "inos/abi.h"           /* struct rlimit, RLIMIT_..., PRIO_... */
typedef uint64_t rlim_t;
int getrlimit(int resource, struct rlimit *out);
int setrlimit(int resource, const struct rlimit *limit);
int getpriority(int which, int who);
int setpriority(int which, int who, int value);
