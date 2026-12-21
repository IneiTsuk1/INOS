#pragma once
#include <stdint.h>

/* A date and time, as the clock chip keeps it (UTC in QEMU). */
struct date_time {
    int year, month, day;           /* month 1-12, day 1-31   */
    int hour, minute, second;
};

/* Read the battery-backed real-time clock in the CMOS chip. */
void rtc_read(struct date_time *out);

/* Seconds since 1 January 1970 (Unix time), as file systems store it. */
uint32_t rtc_now(void);

/* Convert between a date and Unix time. */
uint32_t date_to_unix(const struct date_time *t);
void unix_to_date(uint32_t seconds, struct date_time *out);

/* 0 for Sunday, 1 for Monday, ... */
int day_of_week(uint32_t seconds);
