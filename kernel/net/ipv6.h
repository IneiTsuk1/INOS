#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "net.h"
#include "packet.h"

/* IPv6 and ICMPv6 (item 60): neighbour discovery instead of ARP (RFC 4861),
   and addresses that the machine makes itself, from what the network's
   router announces (SLAAC, RFC 4862), instead of DHCP. */

#define IPV6_HEADER 40
#define IPV6_PAYLOAD_MAX (1500 - IPV6_HEADER)
#define IP_PROTOCOL_ICMPV6 58
#define ICMPV6_ECHO_REQUEST 128
#define ICMPV6_ECHO_REPLY   129

/* How this machine is set up for IPv6. Zero: not there (yet). */
struct ipv6_config {
    struct net_addr link_local;     /* fe80::..., for our own network only  */
    struct net_addr address;        /* ours for everywhere else             */
    int prefix_length;
    bool on_link;                   /* others with this prefix are on our network */
    struct net_addr gateway;
    struct net_addr dns;
};

/* Make a link-local address, check that nobody else has it, and ask for
   routers. Goes on in ipv6_tick. */
void ipv6_init(void);
void ipv6_tick(void);

/* A copy of the settings. Addresses still being checked are left out. */
void ipv6_get_config(struct ipv6_config *out);

/* Look for a router again (after `dhcp`). */
void ipv6_solicit(void);

/* As net_source and ip_send. */
struct net_addr ipv6_source(struct net_addr to);
bool ipv6_send(struct net_addr from, struct net_addr to, uint8_t protocol, uint8_t hop_limit,
               struct packet *p);

/* A received IPv6 packet, from a net thread. Takes it over. */
void ipv6_receive(struct packet *p);

/* Ask the network who has `address`. The answer goes to neighbour.c. */
void ipv6_ask(struct net_addr address);
