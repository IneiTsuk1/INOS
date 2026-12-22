/* Calendar time (time.h). inos keeps UTC and has no time zones, so local
   time is UTC and mktime is timegm. */
#include "libc.h"

clock_t clock(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) < 0) return (clock_t)-1;
    return (clock_t)(ts.tv_sec * CLOCKS_PER_SEC + ts.tv_nsec / (1000000000 / CLOCKS_PER_SEC));
}

double difftime(time_t end, time_t start) {
    return (double)(end - start);
}

/* Days since 1970-01-01 to a date, and back (Howard Hinnant's algorithms,
   valid for any year). */
static void civil_from_days(int64_t days, int64_t *year, int *month, int *day) {
    days += 719468;
    int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    int64_t doe = days - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    *day = (int)(doy - (153 * mp + 2) / 5 + 1);
    *month = (int)(mp < 10 ? mp + 3 : mp - 9);
    *year = yoe + era * 400 + (*month <= 2);
}

static int64_t days_from_civil(int64_t year, int month, int day) {
    year -= month <= 2;
    int64_t era = (year >= 0 ? year : year - 399) / 400;
    int64_t yoe = year - era * 400;
    int64_t doy = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static bool leap(int64_t year) {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

struct tm *gmtime_r(const time_t *t, struct tm *out) {
    int64_t s = *t;
    int64_t days = s / 86400, rest = s % 86400;
    if (rest < 0) rest += 86400, days--;
    int64_t year;
    int month, day;
    civil_from_days(days, &year, &month, &day);
    if (year - 1900 > INT32_MAX || year - 1900 < INT32_MIN) {
        errno = ERANGE;
        return NULL;
    }
    out->tm_sec = (int)(rest % 60);
    out->tm_min = (int)(rest / 60 % 60);
    out->tm_hour = (int)(rest / 3600);
    out->tm_mday = day;
    out->tm_mon = month - 1;
    out->tm_year = (int)(year - 1900);
    out->tm_wday = (int)(((days % 7) + 11) % 7);         /* 1970-01-01 was a Thursday */
    out->tm_yday = (int)(days - days_from_civil(year, 1, 1));
    out->tm_isdst = 0;
    out->tm_gmtoff = 0;
    out->tm_zone = "UTC";
    return out;
}

struct tm *gmtime(const time_t *t) {
    static struct tm result;
    return gmtime_r(t, &result);
}

struct tm *localtime_r(const time_t *t, struct tm *out) { return gmtime_r(t, out); }
struct tm *localtime(const time_t *t) { return gmtime(t); }

/* Fields out of range carry into the next (60 minutes is an hour more),
   and the struct is filled in again, as C asks. */
time_t timegm(struct tm *tm) {
    int64_t year = (int64_t)tm->tm_year + 1900;
    int64_t month = tm->tm_mon;
    year += month / 12;
    month %= 12;
    if (month < 0) month += 12, year--;
    int64_t days = days_from_civil(year, (int)month + 1, 1) + tm->tm_mday - 1;
    time_t t = days * 86400 + (int64_t)tm->tm_hour * 3600 + (int64_t)tm->tm_min * 60 + tm->tm_sec;
    if (gmtime_r(&t, tm) == NULL) return (time_t)-1;
    return t;
}

time_t mktime(struct tm *tm) { return timegm(tm); }

static const char *const day_names[] = {
    "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *const month_names[] = {
    "January", "February", "March", "April", "May", "June", "July",
    "August", "September", "October", "November", "December" };

char *asctime(const struct tm *tm) {
    static char text[64];
    strftime(text, sizeof(text), "%a %b %e %H:%M:%S %Y\n", tm);
    return text;
}

char *ctime(const time_t *t) {
    struct tm tm;
    return gmtime_r(t, &tm) ? asctime(&tm) : NULL;
}

/* ISO 8601 week-based year and week (%G, %V). */
static void iso_week(const struct tm *tm, int64_t *year, int *week) {
    int64_t y = (int64_t)tm->tm_year + 1900;
    int wday = (tm->tm_wday + 6) % 7;                    /* Monday 0 */
    int w = (tm->tm_yday - wday + 10) / 7;
    if (w < 1) {
        y--;
        int days = leap(y) ? 366 : 365;
        w = (tm->tm_yday + days - wday + 10) / 7;
    } else if (w == 53) {
        int days = leap(y) ? 366 : 365;
        if (tm->tm_yday - wday + 3 >= days) y++, w = 1;   /* Thursday of its week is next year */
    }
    *year = y;
    *week = w;
}

size_t strftime(char *out, size_t size, const char *f, const struct tm *tm) {
    size_t used = 0;
    for (; *f; f++) {
        char piece[64];
        const char *text = piece;
        piece[0] = '\0';
        if (*f != '%') {
            piece[0] = *f;
            piece[1] = '\0';
        } else {
            f++;
            if (*f == 'E' || *f == 'O') f++;             /* other eras and digits: none */
            int64_t year = (int64_t)tm->tm_year + 1900;
            int hour12 = tm->tm_hour % 12 ? tm->tm_hour % 12 : 12;
            switch (*f) {
            case 'a': snprintf(piece, sizeof(piece), "%.3s", day_names[tm->tm_wday % 7]); break;
            case 'A': text = day_names[tm->tm_wday % 7]; break;
            case 'b': case 'h': snprintf(piece, sizeof(piece), "%.3s", month_names[tm->tm_mon % 12]); break;
            case 'B': text = month_names[tm->tm_mon % 12]; break;
            case 'c': strftime(piece, sizeof(piece), "%a %b %e %H:%M:%S %Y", tm); break;
            case 'C': snprintf(piece, sizeof(piece), "%02ld", (long)(year / 100)); break;
            case 'd': snprintf(piece, sizeof(piece), "%02d", tm->tm_mday); break;
            case 'D': strftime(piece, sizeof(piece), "%m/%d/%y", tm); break;
            case 'e': snprintf(piece, sizeof(piece), "%2d", tm->tm_mday); break;
            case 'F': strftime(piece, sizeof(piece), "%Y-%m-%d", tm); break;
            case 'g': case 'G': case 'V': {
                int64_t iso_year;
                int week;
                iso_week(tm, &iso_year, &week);
                if (*f == 'V') snprintf(piece, sizeof(piece), "%02d", week);
                else if (*f == 'G') snprintf(piece, sizeof(piece), "%ld", (long)iso_year);
                else snprintf(piece, sizeof(piece), "%02ld", (long)(iso_year % 100));
                break;
            }
            case 'H': snprintf(piece, sizeof(piece), "%02d", tm->tm_hour); break;
            case 'I': snprintf(piece, sizeof(piece), "%02d", hour12); break;
            case 'j': snprintf(piece, sizeof(piece), "%03d", tm->tm_yday + 1); break;
            case 'm': snprintf(piece, sizeof(piece), "%02d", tm->tm_mon + 1); break;
            case 'M': snprintf(piece, sizeof(piece), "%02d", tm->tm_min); break;
            case 'n': text = "\n"; break;
            case 'p': text = tm->tm_hour < 12 ? "AM" : "PM"; break;
            case 'r': strftime(piece, sizeof(piece), "%I:%M:%S %p", tm); break;
            case 'R': strftime(piece, sizeof(piece), "%H:%M", tm); break;
            case 's': {
                struct tm copy = *tm;
                snprintf(piece, sizeof(piece), "%ld", (long)timegm(&copy));
                break;
            }
            case 'S': snprintf(piece, sizeof(piece), "%02d", tm->tm_sec); break;
            case 't': text = "\t"; break;
            case 'T': strftime(piece, sizeof(piece), "%H:%M:%S", tm); break;
            case 'u': snprintf(piece, sizeof(piece), "%d", tm->tm_wday ? tm->tm_wday : 7); break;
            case 'U': snprintf(piece, sizeof(piece), "%02d", (tm->tm_yday + 7 - tm->tm_wday) / 7); break;
            case 'w': snprintf(piece, sizeof(piece), "%d", tm->tm_wday); break;
            case 'W': snprintf(piece, sizeof(piece), "%02d", (tm->tm_yday + 7 - (tm->tm_wday + 6) % 7) / 7); break;
            case 'x': strftime(piece, sizeof(piece), "%m/%d/%y", tm); break;
            case 'X': strftime(piece, sizeof(piece), "%H:%M:%S", tm); break;
            case 'y': snprintf(piece, sizeof(piece), "%02ld", (long)(year % 100)); break;
            case 'Y': snprintf(piece, sizeof(piece), "%ld", (long)year); break;
            case 'z': text = "+0000"; break;
            case 'Z': text = "UTC"; break;
            case '%': text = "%"; break;
            case '\0': f--; text = ""; break;
            default: return 0;                            /* not a conversion */
            }
        }
        size_t n = strlen(text);
        if (used + n >= size) return 0;                  /* C: 0 if it does not fit */
        memcpy(out + used, text, n);
        used += n;
    }
    if (used >= size) return 0;
    out[used] = '\0';
    return used;
}
