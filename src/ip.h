#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "net.h"
#include "packet.h"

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

/* The most that fits in one packet after its IPv4 header. */
#define IP_PAYLOAD_MAX    (1500 - IP_HEADER)

/* The Internet checksum: the ones' complement of the ones' complement sum
   of the data as 16-bit words. `start` lets a caller add a pseudo-header. */
uint16_t ip_checksum(const void *data, size_t length, uint32_t start);

/* The address of ours that packets to `to` come from: 127.0.0.1 for
   127.x.x.x, else this machine's own. 0 if it has none. */
ip_addr ip_source(ip_addr to);

/* Send `p`, which holds the payload, to `to`. Picks the next hop (this
   machine itself; on our network, `to`; else the gateway). False if there
   is no way there. Never waits. */
bool ip_send(ip_addr from, ip_addr to, uint8_t protocol, struct packet *p);

/* A received IPv4 packet, from a net thread. Takes it over. */
void ip_receive(struct packet *p);

/* Send one echo request (a ping) and wait up to `ms` for the reply, over
   IPv4 or IPv6. One at a time: another thread's waits until this is done.
   Returns the round trip in microseconds, or -1. */
int64_t icmp_ping(struct net_addr to, uint64_t ms, uint8_t *ttl);

/* An echo reply came (ICMP, or ICMPv6 from ipv6.c): what the ping waits
   for? `message` starts at the type. */
#define PING_ID 0x4f53              /* "OS": tells our pings from anyone else's */
#define PING_DATA 32                /* bytes of payload, like Windows' ping */
struct icmp_echo {
    uint8_t type;                   /* 8: echo request, 0: echo reply; ICMPv6: 128, 129 */
    uint8_t code;
    uint16_t checksum;
    uint16_t id;
    uint16_t sequence;
} __attribute__((packed));
void icmp_ping_reply(struct net_addr from, const struct icmp_echo *message, uint8_t ttl);

/* Echo requests we answered. */
uint64_t icmp_answered(void);
void icmp_count_answer(void);

/* An error about a packet we sent, of which `packet` is the start: the
   ports are at `ports`. Says so on the console, and tells TCP the biggest
   packet that fits (`mtu`, if not 0) on the way there. */
void icmp_problem(struct net_addr teller, struct net_addr from, struct net_addr to, uint8_t protocol,
                  const uint8_t *ports, uint8_t code, uint32_t mtu);

/* Tell the sender of `p` (a whole IPv4 packet we received) that it could
   not be delivered: ICMP "destination unreachable" with this code (3: port
   unreachable). Step 48. */
#define ICMP_PORT_UNREACHABLE 3
void icmp_unreachable(const struct packet *p, uint8_t code);
