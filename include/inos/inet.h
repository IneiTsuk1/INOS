/* IPv4 and IPv6 addresses as text, for the kernel and for programs: both
   are built from this file, as from the rest of include/inos. An address
   here is 16 bytes in network order; an IPv4 one is kept as ::ffff:a.b.c.d
   (RFC 4291, 2.5.5.2), so one piece of code can handle both. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define INET_TEXT 46                /* the longest address, with its '\0' */

static inline bool inet_is_v4(const uint8_t a[16]) {
    for (int i = 0; i < 10; i++) if (a[i] != 0) return false;
    return a[10] == 0xFF && a[11] == 0xFF;
}

static inline char *inet_put_decimal(char *p, uint32_t value) {
    if (value >= 100) *p++ = (char)('0' + value / 100);
    if (value >= 10) *p++ = (char)('0' + value / 10 % 10);
    *p++ = (char)('0' + value % 10);
    return p;
}

/* "10.0.2.15" or "fe80::5054:ff:fe12:3456", as RFC 5952 wants it: the
   longest run of zero groups becomes "::". */
static inline const char *inet_to_text(const uint8_t a[16], char out[INET_TEXT]) {
    char *p = out;
    if (inet_is_v4(a)) {
        for (int i = 12; i < 16; i++) {
            p = inet_put_decimal(p, a[i]);
            *p++ = i < 15 ? '.' : '\0';
        }
        return out;
    }
    int best = -1, best_length = 1;             /* a single zero group stays "0" */
    for (int i = 0; i < 8; i++) {
        int n = 0;
        while (i + n < 8 && a[2 * (i + n)] == 0 && a[2 * (i + n) + 1] == 0) n++;
        if (n > best_length) {
            best = i;
            best_length = n;
        }
    }
    for (int i = 0; i < 8; i++) {
        if (i == best) {
            *p++ = ':';
            if (i == 0) *p++ = ':';
            i += best_length - 1;
            if (i == 7) break;
            continue;
        }
        uint32_t group = (uint32_t)a[2 * i] << 8 | a[2 * i + 1];
        bool started = false;
        for (int shift = 12; shift >= 0; shift -= 4) {
            uint32_t digit = (group >> shift) & 15;
            if (digit == 0 && !started && shift != 0) continue;
            started = true;
            *p++ = "0123456789abcdef"[digit];
        }
        if (i < 7) *p++ = ':';
    }
    *p = '\0';
    return out;
}

/* Four numbers from 0 to 255 at `text`, up to its end. */
static inline bool inet_parse_v4(const char *text, uint8_t out[4]) {
    for (int part = 0; part < 4; part++) {
        uint32_t value = 0;
        if (*text < '0' || *text > '9') return false;
        while (*text >= '0' && *text <= '9') {
            value = value * 10 + (uint32_t)(*text++ - '0');
            if (value > 255) return false;
        }
        out[part] = (uint8_t)value;
        if (part < 3 && *text++ != '.') return false;
    }
    return *text == '\0';
}

/* The other way: false if it is not an address of either kind. */
static inline bool inet_from_text(const char *text, uint8_t out[16]) {
    uint8_t groups[16];
    int at = 0, gap = -1;                       /* bytes so far; where "::" was */
    for (int i = 0; i < 16; i++) out[i] = 0;
    if (inet_parse_v4(text, out + 12)) {
        out[10] = out[11] = 0xFF;
        return true;
    }
    for (int i = 12; i < 16; i++) out[i] = 0;   /* inet_parse_v4 may have begun */
    if (text[0] == ':') {
        if (text[1] != ':') return false;
        gap = 0;
        text += 2;
    }
    while (*text != '\0') {
        uint32_t value = 0;
        int digits = 0;
        if (at <= 12 && (at == 12 || gap >= 0) && inet_parse_v4(text, groups + at)) {   /* ::ffff:1.2.3.4 */
            at += 4;
            break;
        }
        for (;; text++, digits++) {
            char c = *text;
            uint32_t digit;
            if (c >= '0' && c <= '9') digit = (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') digit = (uint32_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') digit = (uint32_t)(c - 'A' + 10);
            else break;
            value = value << 4 | digit;
        }
        if (digits == 0 || digits > 4 || at > 14) return false;
        groups[at++] = (uint8_t)(value >> 8);
        groups[at++] = (uint8_t)value;
        if (*text == '\0') break;
        if (*text++ != ':') return false;
        if (*text == ':') {
            if (gap >= 0) return false;         /* only one "::" */
            gap = at;
            text++;
        } else if (*text == '\0') {
            return false;                       /* a ':' at the end */
        }
    }
    if (gap < 0 ? at != 16 : at > 14) return false;
    int tail = gap < 0 ? 0 : at - gap, head = at - tail;
    for (int i = 0; i < head; i++) out[i] = groups[i];
    for (int i = 0; i < tail; i++) out[16 - tail + i] = groups[head + i];
    return true;
}
