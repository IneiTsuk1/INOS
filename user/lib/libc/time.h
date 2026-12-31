#pragma once
#include "sys/types.h"
#include "inos/abi.h"           /* struct timespec, CLOCK_... */

int clock_gettime(clockid_t clock, struct timespec *out);
int clock_getres(clockid_t clock, struct timespec *out);
int nanosleep(const struct timespec *request, struct timespec *left);
int clock_nanosleep(clockid_t clock, int flags, const struct timespec *request,
                    struct timespec *left);
time_t time(time_t *out);

/* Calendar time (time.c). inos keeps UTC and has no time zones: local
   time is UTC. */
typedef long clock_t;
#define CLOCKS_PER_SEC 1000000l

struct tm {
    int tm_sec, tm_min, tm_hour;    /* 0-60, 0-59, 0-23 */
    int tm_mday, tm_mon, tm_year;   /* 1-31, 0-11, years since 1900 */
    int tm_wday, tm_yday;           /* 0-6 from Sunday, 0-365 */
    int tm_isdst;                   /* always 0 */
    long tm_gmtoff;
    const char *tm_zone;
};

clock_t clock(void);                /* CPU time used, in CLOCKS_PER_SEC */
double difftime(time_t end, time_t start);
time_t mktime(struct tm *tm);
time_t timegm(struct tm *tm);
struct tm *gmtime(const time_t *t);
struct tm *gmtime_r(const time_t *t, struct tm *out);
struct tm *localtime(const time_t *t);
struct tm *localtime_r(const time_t *t, struct tm *out);
char *asctime(const struct tm *tm);
char *ctime(const time_t *t);
size_t strftime(char *out, size_t size, const char *format, const struct tm *tm);
