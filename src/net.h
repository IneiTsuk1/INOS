#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The network stack (steps 46 to 49). Step 46: Ethernet and ARP. */

/* Network byte order is big-endian; x86 is little-endian. */
static inline uint16_t htons(uint16_t x) { return (uint16_t)((x << 8) | (x >> 8)); }
static inline uint16_t ntohs(uint16_t x) { return htons(x); }
static inline uint32_t htonl(uint32_t x) { return __builtin_bswap32(x); }
static inline uint32_t ntohl(uint32_t x) { return __builtin_bswap32(x); }

/* An IPv4 address, kept in host byte order: 10.0.2.15 is 0x0A00020F. */
typedef uint32_t ip_addr;
#define IP(a, b, c, d) (((ip_addr)(a) << 24) | ((b) << 16) | ((c) << 8) | (d))

struct ethernet_header {
    uint8_t destination[6];
    uint8_t source[6];
    uint16_t type;                  /* 0x0800 IPv4, 0x0806 ARP (big-endian) */
} __attribute__((packed));

#define ETHERTYPE_IPV4 0x0800
#define ETHERTYPE_ARP  0x0806

/* How this machine is set up on the network. */
struct net_config {
    uint8_t mac[6];
    ip_addr address;                /* ours                                  */
    ip_addr netmask;                /* which addresses are on our network    */
    ip_addr gateway;                /* where everything else goes            */
    ip_addr dns;                    /* who turns names into addresses (step 48) */
    uint32_t lease_seconds;         /* how long DHCP lent us the address (0: not from DHCP) */
};
extern struct net_config net;

/* Start the net thread, after e1000e_init. */
void net_init(void);

/* Called from the card's interrupt: frames are waiting. */
void net_wake(void);

/* Send `length` bytes of payload, which start ETHERNET_HEADER bytes into
   `frame`, to `mac` with this Ethernet type. Fills in the header. */
#define ETHERNET_HEADER sizeof(struct ethernet_header)
bool ethernet_send(const uint8_t mac[6], uint16_t type, uint8_t *frame, size_t length);

/* Find the MAC address for `ip` on our network: from the ARP table, or by
   asking (broadcast) and waiting up to `ms` milliseconds for the answer. */
bool arp_resolve(ip_addr ip, uint8_t mac[6], uint64_t ms);

/* Forget what we know about `ip` (arp -d). */
void arp_forget(ip_addr ip);

/* Send an IPv4 packet, which starts ETHERNET_HEADER bytes into `frame`,
   to `hop`, a machine on our network (step 47). On most threads this
   waits up to a second for ARP. The net thread cannot wait for an answer
   that only it can receive: it keeps the frame and sends it when the
   answer comes. */
bool net_send_ipv4(ip_addr hop, uint8_t *frame, size_t length);

extern const uint8_t broadcast_mac[6];

/* Print the ARP table. */
void arp_list(void);

/* "10.0.2.2" -> IP(10,0,2,2). False if it is not four numbers 0-255. */
bool ip_parse(const char *text, ip_addr *out);

/* Print an address as text: kprintf("%s", ip_text(a, buffer)). */
const char *ip_text(ip_addr a, char buffer[16]);
const char *mac_text(const uint8_t mac[6], char buffer[18]);
