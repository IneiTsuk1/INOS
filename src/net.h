#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "inos/inet.h"

struct packet;

/* The network stack (steps 46 to 49). Step 46: Ethernet and ARP. */

/* Network byte order is big-endian; x86 is little-endian. */
static inline uint16_t htons(uint16_t x) { return (uint16_t)((x << 8) | (x >> 8)); }
static inline uint16_t ntohs(uint16_t x) { return htons(x); }
static inline uint32_t htonl(uint32_t x) { return __builtin_bswap32(x); }
static inline uint32_t ntohl(uint32_t x) { return __builtin_bswap32(x); }

/* An IPv4 address, kept in host byte order: 10.0.2.15 is 0x0A00020F. */
typedef uint32_t ip_addr;
#define IP(a, b, c, d) (((ip_addr)(a) << 24) | ((b) << 16) | ((c) << 8) | (d))

/* An address of either kind, in network byte order: IPv6, or IPv4 as
   ::ffff:a.b.c.d. TCP, UDP and sockets use these, so that one piece of code
   does both. */
struct net_addr {
    union {
        uint8_t bytes[16];
        uint32_t words[4];
        uint64_t halves[2];
    };
};

static inline struct net_addr addr_v4(ip_addr a) {
    struct net_addr out = { .words = { 0, 0, htonl(0xFFFF), htonl(a) } };
    return out;
}
static inline bool addr_is_v4(struct net_addr a) {
    return a.halves[0] == 0 && a.words[2] == htonl(0xFFFF);
}
static inline ip_addr addr_v4_of(struct net_addr a) { return ntohl(a.words[3]); }
static inline bool addr_equal(struct net_addr a, struct net_addr b) {
    return a.halves[0] == b.halves[0] && a.halves[1] == b.halves[1];
}
static inline bool addr_is_zero(struct net_addr a) { return a.halves[0] == 0 && a.halves[1] == 0; }
static inline const char *addr_text(struct net_addr a, char buffer[INET_TEXT]) {
    return inet_to_text(a.bytes, buffer);
}
static inline bool addr_parse(const char *text, struct net_addr *out) {
    return inet_from_text(text, out->bytes);
}

struct ethernet_header {
    uint8_t destination[6];
    uint8_t source[6];
    uint16_t type;                  /* 0x0800 IPv4, 0x0806 ARP (big-endian) */
} __attribute__((packed));

#define ETHERTYPE_IPV4 0x0800
#define ETHERTYPE_ARP  0x0806
#define ETHERTYPE_IPV6 0x86DD
#define ETHERNET_HEADER sizeof(struct ethernet_header)

/* How this machine is set up on the network. */
struct net_config {
    uint8_t mac[6];
    ip_addr address;                /* ours                                  */
    ip_addr netmask;                /* which addresses are on our network    */
    ip_addr gateway;                /* where everything else goes            */
    ip_addr dns;                    /* who turns names into addresses (step 48) */
    bool fixed;                     /* set by hand: DHCP leaves it alone */
    uint32_t lease_seconds;         /* how long DHCP lent us the address (0: not from DHCP) */
};
extern struct net_config net;

/* Start the threads that handle what arrives, on the card (after
   e1000e_init) and on the loopback interface, which needs no card, and the
   one that watches the clock for TCP, ARP and IPv6. */
void net_init(void);

/* TCP has something to time from now on: look at the clock often. */
void net_clock_wake(void);

/* Called from the card's interrupt: frames are waiting in this queue. */
void net_wake(int queue);

/* Send a packet to `mac` with this Ethernet type. Never waits. */
bool ethernet_send(const uint8_t mac[6], uint16_t type, struct packet *p);

/* Ask the network who has `ip` (ARP). The answer goes to neighbour.c. */
void arp_ask(ip_addr ip);

/* Use another IPv4 address from now on (DHCP, ifconfig, /etc/network):
   `next`'s addresses and lease replace net's. Connections that use the old
   address end if it changed. */
void net_set_address(const struct net_config *next);

/* Could a machine have this address, netmask and gateway? */
bool net_config_ok(const struct net_config *c);

/* /etc/network says how the machine gets its address: "dhcp", or
   "static ADDRESS NETMASK [GATEWAY [DNS]]". Called once the disks are
   mounted. False if there is no such file, or it is damaged. */
bool net_load_config(void);

/* ---- For TCP and UDP: IPv4 and IPv6 alike ---- */

/* The address of ours that packets to `to` come from. All zeros: none, so
   there is no way to get there. */
struct net_addr net_source(struct net_addr to);

/* Send `p`, which holds a TCP or UDP segment. Never waits. */
bool net_send(struct net_addr from, struct net_addr to, uint8_t protocol, struct packet *p);

/* The sum of the pseudo-header that TCP's, UDP's and ICMPv6's checksums
   also cover: both addresses, the protocol and the length. */
uint32_t net_pseudo_sum(struct net_addr from, struct net_addr to, uint8_t protocol, size_t length);

/* Put the checksum of `p` at `offset`, or leave that to the card. */
void net_checksum(struct packet *p, size_t offset, uint32_t pseudo);

/* Is the checksum of what arrived right? */
bool net_checksum_ok(const struct packet *p, uint32_t pseudo);

/* The biggest TCP segment for `to`: 1500 bytes less the headers. */
uint32_t net_segment_size(struct net_addr to);

/* Print the TCP connections and UDP ports, a line each (cmd_net.c). */
void net_list_connections(bool details);

/* Is it a broadcast address: 255.255.255.255, or our network's own? */
bool net_is_broadcast(struct net_addr a);

extern const uint8_t broadcast_mac[6];

/* "10.0.2.2" -> IP(10,0,2,2). False if it is not four numbers 0-255. */
bool ip_parse(const char *text, ip_addr *out);

/* Print an address as text: kprintf("%s", ip_text(a, buffer)). */
const char *ip_text(ip_addr a, char buffer[16]);
const char *mac_text(const uint8_t mac[6], char buffer[18]);
