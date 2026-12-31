#include <stdbool.h>
#include "rtc.h"
#include "io.h"

/* The CMOS chip has 128 bytes of memory, read one at a time: write the
   register number to port 0x70, then read its value from port 0x71. */
#define CMOS_INDEX 0x70
#define CMOS_DATA  0x71

#define REG_SECONDS  0x00
#define REG_MINUTES  0x02
#define REG_HOURS    0x04
#define REG_DAY      0x07
#define REG_MONTH    0x08
#define REG_YEAR     0x09
#define REG_STATUS_A 0x0A           /* bit 7: an update is in progress   */
#define REG_STATUS_B 0x0B           /* bit 2: binary, bit 1: 24-hour     */

static uint8_t cmos_read(uint8_t reg) {
    outb(CMOS_INDEX, reg | 0x80);   /* bit 7 set keeps NMIs switched off */
    return inb(CMOS_DATA);
}

static void read_raw(struct date_time *t) {
    while (cmos_read(REG_STATUS_A) & 0x80) { }   /* wait out an update */
    t->second = cmos_read(REG_SECONDS);
    t->minute = cmos_read(REG_MINUTES);
    t->hour   = cmos_read(REG_HOURS);
    t->day    = cmos_read(REG_DAY);
    t->month  = cmos_read(REG_MONTH);
    t->year   = cmos_read(REG_YEAR);
}

static bool same(const struct date_time *a, const struct date_time *b) {
    return a->second == b->second && a->minute == b->minute && a->hour == b->hour &&
           a->day == b->day && a->month == b->month && a->year == b->year;
}

/* Binary-coded decimal: 0x59 means 59. */
static int from_bcd(int value) {
    return (value & 0x0F) + (value >> 4) * 10;
}

void rtc_read(struct date_time *out) {
    /* The clock can tick between two reads, giving 12:59:59 with the hour
       from before and the minutes from after. Read until two reads agree. */
    struct date_time last;
    read_raw(out);
    do {
        last = *out;
        read_raw(out);
    } while (!same(out, &last));

    uint8_t status_b = cmos_read(REG_STATUS_B);
    bool pm = out->hour & 0x80;                  /* 12-hour clocks mark PM here */
    out->hour &= 0x7F;
    if (!(status_b & 0x04)) {                    /* the usual case: BCD */
        out->second = from_bcd(out->second);
        out->minute = from_bcd(out->minute);
        out->hour   = from_bcd(out->hour);
        out->day    = from_bcd(out->day);
        out->month  = from_bcd(out->month);
        out->year   = from_bcd(out->year);
    }
    if (!(status_b & 0x02)) {                    /* 12-hour clock */
        out->hour %= 12;
        if (pm) out->hour += 12;
    }
    out->year += 2000;                           /* the chip keeps two digits */
}

/* Days from 1 January 1970 to the given date, for any date after it.
   This is the "days from civil" method, which treats March as the first
   month so that the leap day comes last. */
static int64_t days_from_date(int year, int month, int day) {
    year -= month <= 2;
    int64_t era = year / 400;
    int64_t year_of_era = year - era * 400;
    int64_t day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int64_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097 + day_of_era - 719468;
}

uint32_t date_to_unix(const struct date_time *t) {
    int64_t days = days_from_date(t->year, t->month, t->day);
    return days * 86400 + t->hour * 3600 + t->minute * 60 + t->second;
}

void unix_to_date(uint32_t seconds, struct date_time *out) {
    int64_t days = seconds / 86400;
    uint32_t rest = seconds % 86400;
    out->hour = rest / 3600;
    out->minute = rest / 60 % 60;
    out->second = rest % 60;
    /* The reverse of days_from_date. */
    days += 719468;
    int64_t era = days / 146097;
    int64_t day_of_era = days - era * 146097;
    int64_t year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    int64_t day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    int64_t mp = (5 * day_of_year + 2) / 153;
    out->day = day_of_year - (153 * mp + 2) / 5 + 1;
    out->month = mp < 10 ? mp + 3 : mp - 9;
    out->year = year_of_era + era * 400 + (out->month <= 2);
}

uint32_t rtc_now(void) {
    struct date_time t;
    rtc_read(&t);
    return date_to_unix(&t);
}

int day_of_week(uint32_t seconds) {
    return (seconds / 86400 + 4) % 7;            /* 1 January 1970 was a Thursday */
}
