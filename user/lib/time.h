#pragma once
#include "sys/types.h"
#include "inos/abi.h"           /* struct timespec, CLOCK_... */

int clock_gettime(clockid_t clock, struct timespec *out);
int clock_getres(clockid_t clock, struct timespec *out);
int nanosleep(const struct timespec *request, struct timespec *left);
int clock_nanosleep(clockid_t clock, int flags, const struct timespec *request,
                    struct timespec *left);
time_t time(time_t *out);
