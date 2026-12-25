#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "ip.h"

/* UDP (step 48): ports on top of IPv4, one datagram at a time. */

struct udp_header {
    uint16_t source_port;
    uint16_t destination_port;
    uint16_t length;                /* header and data, in bytes */
    uint16_t checksum;              /* 0 means "not computed"   */
} __attribute__((packed));

#define UDP_HEADER sizeof(struct udp_header)
#define UDP_PAYLOAD_MAX    (IP_PAYLOAD_MAX - UDP_HEADER)    /* over IPv6, 20 bytes less */

/* Called on a net thread with each datagram that arrives for a port, in
   the packet it came in. `context` is what was given to udp_bind (step 51:
   the socket). True: the handler keeps the packet, and frees it later. */
typedef bool (*udp_handler)(void *context, struct net_addr from, uint16_t from_port, struct packet *p);

/* Deliver datagrams for `port`, over IPv4 and IPv6, to `handler`, passing it
   `context`. False if the port is taken or the table is full. udp_unbind
   gives the port back; once it returns, the handler is not running and is
   never called for that port again. */
bool udp_bind(uint16_t port, udp_handler handler, void *context);
void udp_unbind(uint16_t port);

/* A free port, bound as udp_bind does: a random one, so that nobody can
   guess where an answer is expected. 0 if there is none. */
uint16_t udp_bind_any(udp_handler handler, void *context);

/* Send `p`, which holds the data. Takes it over. udp_send_from chooses the
   source address too (DHCP renews from the address it has). Never waits. */
bool udp_send(struct net_addr to, uint16_t from_port, uint16_t to_port, struct packet *p);
bool udp_send_from(struct net_addr from, struct net_addr to, uint16_t from_port, uint16_t to_port,
                   struct packet *p);

/* A packet with a copy of `length` bytes of data in it, for udp_send. */
struct packet *udp_packet(const void *data, size_t length);

/* A received UDP datagram, from ip_receive or ipv6_receive. */
enum udp_result {
    UDP_DONE,                       /* handled, or damaged: free the packet     */
    UDP_KEPT,                       /* somebody has the packet now              */
    UDP_NOBODY,                     /* nobody listens there: say so with ICMP   */
};
enum udp_result udp_receive(struct net_addr from, struct net_addr to, struct packet *p);

/* The echo service on port 7: sends every datagram straight back. */
void udp_echo_init(void);
uint64_t udp_echoed(void);

/* Every bound port, for netstat. */
int udp_ports(uint16_t *ports, int most);
