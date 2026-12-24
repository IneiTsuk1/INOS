#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "net.h"

/* IPv4 and ICMP (step 47). */

struct ipv4_header {
    uint8_t version_length;         /* 0x45: version 4, 5 words (20 bytes) */
    uint8_t tos;
    uint16_t total_length;          /* header and data, in bytes           */
    uint16_t id;
    uint16_t fragment;              /* flags and offset: we send whole packets */
    uint8_t ttl;                    /* hops left before a router drops it  */
    uint8_t protocol;               /* 1 ICMP, 6 TCP, 17 UDP               */
    uint16_t checksum;
    uint32_t source;
    uint32_t destination;
} __attribute__((packed));

#define IP_HEADER sizeof(struct ipv4_header)
#define IP_PROTOCOL_ICMP 1
#define IP_PROTOCOL_TCP  6
#define IP_PROTOCOL_UDP  17

/* Room for the Ethernet and IPv4 headers in front of a payload. */
#define IP_PAYLOAD_OFFSET (ETHERNET_HEADER + IP_HEADER)
#define IP_PAYLOAD_MAX    (1500 - IP_HEADER)

/* The Internet checksum: the ones' complement of the ones' complement sum
   of the data as 16-bit words. `start` lets a caller add a pseudo-header. */
uint16_t ip_checksum(const void *data, size_t length, uint32_t start);

/* Send `length` bytes of payload, at IP_PAYLOAD_OFFSET in `frame`, to `to`.
   Picks the next hop (on our network: `to` itself; else the gateway) and
   finds its MAC with ARP. False if it could not. */
bool ip_send(ip_addr to, uint8_t protocol, uint8_t *frame, size_t length);

/* A received IPv4 packet, from the net thread. */
void ip_receive(const uint8_t *data, size_t length);

/* Send one echo request (a ping) and wait up to `ms` for the reply. One
   at a time: another thread's waits until this is done.
   Returns the round trip in microseconds, or -1. */
int64_t icmp_ping(ip_addr to, uint64_t ms, uint8_t *ttl);

/* Echo requests we answered. */
uint64_t icmp_answered(void);

/* Tell the sender of `packet` (a whole IPv4 packet we received) that it
   could not be delivered: ICMP "destination unreachable" with this code
   (3: port unreachable). Step 48. */
#define ICMP_PORT_UNREACHABLE 3
void icmp_unreachable(const uint8_t *packet, size_t length, uint8_t code);
