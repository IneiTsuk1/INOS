#pragma once
#include "sys/types.h"
#include "inos/abi.h"           /* struct timeval */

struct timezone {
    int tz_minuteswest, tz_dsttime;
};
int gettimeofday(struct timeval *out, struct timezone *zone);
