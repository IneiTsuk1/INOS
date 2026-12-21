/* Helpers for network programs (step 51): text, addresses and a DNS
   resolver, all in user mode on top of the socket calls. On Unix, the C
   library has these (inet_pton, getaddrinfo); the kernel does not. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "syscall.h"

static inline uint64_t text_length(const char *text) {
    uint64_t length = 0;
    while (text[length]) length++;
    return length;
}

static inline bool same_text(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static inline bool starts_with(const char *text, const char *start) {
    while (*start) {
        if (*text++ != *start++) return false;
    }
    return true;
}

/* Copy `text` to the end of `out`, a buffer of `size` bytes, cutting it
   short rather than overflowing. */
static inline void append(char *out, uint64_t size, const char *text) {
    uint64_t at = text_length(out);
    while (*text && at + 1 < size) out[at++] = *text++;
    out[at] = '\0';
}

/* Write `value` in decimal into `out` (at least 21 bytes). */
static inline char *number_text(uint64_t value, char *out) {
    char digits[20];
    int count = 0;
    do { digits[count++] = '0' + value % 10; value /= 10; } while (value);
    for (int i = 0; i < count; i++) out[i] = digits[count - 1 - i];
    out[count] = '\0';
    return out;
}

/* "1234" -> 1234. False if it is not a number. */
static inline bool parse_number(const char *text, uint64_t *out) {
    uint64_t value = 0;
    if (*text == '\0') return false;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || value > 0xFFFFFFFFull) return false;
        value = value * 10 + (uint64_t)(*text - '0');
    }
    *out = value;
    return true;
}

/* "10.0.2.2" -> 0x0A000202. False if it is not an IPv4 address. */
static inline bool parse_ip(const char *text, uint32_t *out) {
    uint32_t result = 0;
    for (int part = 0; part < 4; part++) {
        if (*text < '0' || *text > '9') return false;
        uint32_t value = 0;
        while (*text >= '0' && *text <= '9') {
            value = value * 10 + (uint32_t)(*text++ - '0');
            if (value > 255) return false;
        }
        result = (result << 8) | value;
        if (part < 3 && *text++ != '.') return false;
    }
    if (*text != '\0') return false;
    *out = result;
    return true;
}

/* 0x0A000202 -> "10.0.2.2". */
static inline char *ip_text(uint32_t ip, char out[16]) {
    out[0] = '\0';
    for (int part = 3; part >= 0; part--) {
        char number[21];
        append(out, 16, number_text((ip >> (8 * part)) & 0xFF, number));
        if (part) append(out, 16, ".");
    }
    return out;
}

/* Split the program's arguments at spaces into `words`. Returns how many. */
static inline int split_args(char *text, char **words, int max) {
    int count = 0;
    while (*text && count < max) {
        while (*text == ' ') text++;
        if (*text == '\0') break;
        words[count++] = text;
        while (*text && *text != ' ') text++;
        if (*text) *text++ = '\0';
    }
    return count;
}

/* ---- A DNS resolver ------------------------------------------------------
   The same questions as the kernel's dns.c (step 48), asked from user
   mode over a UDP socket. The server's address comes from
   /etc/resolv.conf, which the kernel writes after DHCP. */

/* The DNS server named in /etc/resolv.conf ("nameserver 10.0.2.3"). */
static inline bool dns_server(uint32_t *out) {
    char text[128];
    int file = open("/etc/resolv.conf", OPEN_READ);
    if (file < 0) return false;
    int64_t n = read(file, text, sizeof(text) - 1);
    close(file);
    if (n <= 0) return false;
    text[n] = '\0';
    if (!starts_with(text, "nameserver ")) return false;
    char *ip = text + 11, *end = ip;
    while (*end && *end != '\n' && *end != ' ') end++;
    *end = '\0';
    return parse_ip(ip, out);
}

/* Turn "github.com" into 6 "github" 3 "com" 0. Returns the length, or 0
   if the name is not valid. */
static inline uint64_t dns_put_name(uint8_t *out, const char *name) {
    uint64_t at = 0;
    while (*name) {
        uint64_t label = 0;
        while (name[label] && name[label] != '.') label++;
        if (label == 0 || label > 63 || at + label + 2 > 255) return 0;
        out[at++] = (uint8_t)label;
        for (uint64_t i = 0; i < label; i++) out[at++] = (uint8_t)name[i];
        name += label;
        if (*name == '.') name++;
    }
    out[at++] = 0;
    return at > 1 ? at : 0;
}

/* Step over a name in an answer; names there may end in a 2-byte
   pointer to an earlier name. Returns where it ends, or 0. */
static inline uint64_t dns_skip_name(const uint8_t *m, uint64_t length, uint64_t at) {
    while (at < length) {
        if ((m[at] & 0xC0) == 0xC0) return at + 2;       /* pointer: the name ends */
        if (m[at] == 0) return at + 1;
        at += 1 + m[at];
    }
    return 0;
}

/* The first IPv4 address in an answer `a` of `n` bytes, into *out.
   Returns NULL, or what went wrong. */
static inline const char *dns_read_answer(const uint8_t *a, uint64_t n, uint32_t *out) {
    if ((a[3] & 0x0F) == 3) return "no such name";
    if ((a[3] & 0x0F) != 0) return "the server failed";
    uint64_t at = dns_skip_name(a, n, 12);              /* past our question's name */
    if (at == 0) return "a broken answer";
    at += 4;                                            /* and its type and class   */
    int answers = a[6] << 8 | a[7];
    for (int i = 0; i < answers; i++) {
        at = dns_skip_name(a, n, at);
        if (at == 0 || at + 10 > n) break;
        int type = a[at] << 8 | a[at + 1];
        uint64_t data_length = (uint64_t)(a[at + 8] << 8 | a[at + 9]);
        at += 10;
        if (type == 1 && data_length == 4 && at + 4 <= n) {
            *out = (uint32_t)a[at] << 24 | (uint32_t)a[at + 1] << 16 |
                   (uint32_t)a[at + 2] << 8 | a[at + 3];
            return 0;
        }
        at += data_length;                              /* a CNAME or such: skip it */
    }
    return "no IPv4 address";
}

/* Look `name` up. Returns NULL and the address in *out, or what went
   wrong. A name that is already an address needs no question. */
static inline const char *resolve(const char *name, uint32_t *out) {
    if (parse_ip(name, out)) return 0;
    uint32_t server;
    if (!dns_server(&server)) return "no DNS server in /etc/resolv.conf";
    uint8_t m[512];
    uint64_t id = (uptime() * 2654435761u) & 0xFFFF;    /* different each time */
    for (int i = 0; i < 12; i++) m[i] = 0;
    m[0] = (uint8_t)(id >> 8); m[1] = (uint8_t)id;
    m[2] = 0x01;                                         /* recursion desired */
    m[5] = 1;                                            /* one question      */
    uint64_t name_length = dns_put_name(m + 12, name);
    if (name_length == 0) return "not a valid name";
    uint64_t length = 12 + name_length;
    m[length++] = 0; m[length++] = 1;                    /* type A: IPv4 */
    m[length++] = 0; m[length++] = 1;                    /* class IN     */

    int s = socket(SOCKET_UDP);
    if (s < 0) return "no socket";
    timeout(s, 2000);                                    /* recvfrom waits 2 s at most */
    struct net_address to = { server, 53, 0 }, from;
    const char *error = "no answer";
    bool answered = false;
    for (int attempt = 0; attempt < 2 && !answered; attempt++) {
        if (sendto(s, m, length, &to) < 0) break;
        uint8_t a[512];
        int64_t n;
        /* -1 when the 2 seconds are up. Skip anything that is not the
           server answering our question: anyone can send to our port. */
        while ((n = recvfrom(s, a, sizeof(a), &from)) >= 0) {
            if (from.ip != server || from.port != 53 || n < 12 || a[0] != m[0] || a[1] != m[1]) {
                continue;
            }
            answered = true;
            error = dns_read_answer(a, (uint64_t)n, out);
            break;
        }
    }
    close(s);
    return error;
}
