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
#define UDP_PAYLOAD_OFFSET (IP_PAYLOAD_OFFSET + UDP_HEADER)
#define UDP_PAYLOAD_MAX    (IP_PAYLOAD_MAX - UDP_HEADER)

/* Called on the net thread with each datagram that arrives for a port.
   `context` is what was given to udp_bind (step 51: the socket). */
typedef void (*udp_handler)(void *context, ip_addr from, uint16_t from_port,
                            const uint8_t *data, size_t length);

/* Deliver datagrams for `port` to `handler`, passing it `context`. False
   if the port is taken or the table is full. udp_unbind gives the port
   back; once it returns, the handler is not running and is never called
   for that port again. */
bool udp_bind(uint16_t port, udp_handler handler, void *context);
void udp_unbind(uint16_t port);

/* Send `length` bytes, at UDP_PAYLOAD_OFFSET in `frame`. */
bool udp_send(ip_addr to, uint16_t from_port, uint16_t to_port, uint8_t *frame, size_t length);

/* A received UDP datagram, from ip_receive. False if nobody listens on
   its port, so that ip_receive can say so with ICMP. */
bool udp_receive(ip_addr from, ip_addr to, const uint8_t *data, size_t length);

/* The echo service on port 7: sends every datagram straight back. */
void udp_echo_init(void);
uint64_t udp_echoed(void);
