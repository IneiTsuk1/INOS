#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "ip.h"

/* TCP (steps 49 and 50, and item 55): reliable byte streams, over IPv4 and
   IPv6. It keeps many segments in flight (up to 252 KiB, with window
   scaling), controls congestion, measures round trips, tells the other end
   which segments arrived out of order (SACK), and lingers in TIME_WAIT.

   Calls that can wait take `nonblock` (then they return -EAGAIN instead)
   and return a negative errno when they fail. */

struct tcp_header {
    uint16_t source_port;
    uint16_t destination_port;
    uint32_t seq;                   /* the number of our first data byte here */
    uint32_t ack;                   /* the next byte we expect from them      */
    uint8_t data_offset;            /* header length in 4-byte words, << 4    */
    uint8_t flags;
    uint16_t window;                /* how many more bytes they may send us   */
    uint16_t checksum;
    uint16_t urgent;
} __attribute__((packed));

#define TCP_HEADER sizeof(struct tcp_header)
#define TCP_FIN 0x01                /* no more data from me     */
#define TCP_SYN 0x02                /* let's start; my first seq */
#define TCP_RST 0x04                /* this connection is over  */
#define TCP_PSH 0x08                /* hand the data on now     */
#define TCP_ACK 0x10                /* the ack field is valid    */

struct tcp_connection;

/* Accept connections to `port` from now on. False if something already
   listens there (step 51) or the table is full. */
bool tcp_listen(uint16_t port);

/* Stop listening on `port`, closing connections nobody accepted yet.
   Never waits. Step 51. */
void tcp_unlisten(uint16_t port);

/* Wait for the next connection to `port`, up to `ms` (0: no limit). */
int64_t tcp_accept(uint16_t port, bool nonblock, uint64_t ms, struct tcp_connection **out);

/* Would tcp_accept(port) return at once? Never waits. For poll. */
bool tcp_accept_ready(uint16_t port);

/* How `c` stands now, for poll: data (or the end) to read, room to
   write, or broken. Never waits. */
void tcp_ready(struct tcp_connection *c, bool *readable, bool *writable, bool *broken);

/* Open a connection to `to`:`port`, waiting up to `ms` for the handshake.
   NULL if they refused (RST) or did not answer. Step 50. */
struct tcp_connection *tcp_connect(struct net_addr to, uint16_t port, uint64_t ms);

/* tcp_connect in two halves (step 51), so that whoever opens a connection
   holds it while waiting: tcp_open sends the SYN and returns at once.
   tcp_wait_open waits up to `ms` for the handshake; if it fails, tcp_close
   the connection. */
int64_t tcp_open(struct net_addr to, uint16_t port, struct tcp_connection **out);
int64_t tcp_wait_open(struct tcp_connection *c, uint64_t ms);

/* 0: open; -EINPROGRESS: the handshake is not done; or what broke it. */
int64_t tcp_status(struct tcp_connection *c);

/* The address and port at each end. Step 51. */
void tcp_peer(const struct tcp_connection *c, struct net_addr *ip, uint16_t *port);
void tcp_local(const struct tcp_connection *c, struct net_addr *ip, uint16_t *port);

/* Wait up to `ms` for data (0: as long as it takes). Returns how many
   bytes were read, or 0 when the other side has closed and everything is
   read. */
int64_t tcp_read(struct tcp_connection *c, void *buffer, size_t size, bool nonblock, uint64_t ms);

/* Queue `length` bytes for sending, waiting while the send buffer is full.
   Returns how many were queued: fewer only with nonblock, or after a signal.
   `more`: another tcp_write follows at once, so keep a last segment that is
   not full until then. */
int64_t tcp_write(struct tcp_connection *c, const void *data, size_t length, bool nonblock, bool more);

/* Send small writes at once, instead of waiting until what was sent
   before is acknowledged, to send them together (TCP_NODELAY). */
void tcp_set_nodelay(struct tcp_connection *c, bool on);

/* We will write no more: the rest of the data goes out, then a FIN. The
   other side can still send, and we read. */
int64_t tcp_shutdown(struct tcp_connection *c);

/* Say we are done. The rest of the data and our FIN go out afterwards;
   `c` must not be used again. Never waits. */
void tcp_close(struct tcp_connection *c);

/* A segment from ip_receive or ipv6_receive, which frees the packet. */
void tcp_receive(struct net_addr from, struct net_addr to, struct packet *p);

/* A router says that packets for this connection may have `mtu` bytes. */
void tcp_path_mtu(struct net_addr local, struct net_addr remote, uint16_t local_port,
                  uint16_t remote_port, uint32_t mtu);

/* We do not have this address any more: its connections end. */
void tcp_address_gone(struct net_addr local);

/* From the network's clock thread: resend lost segments, send delayed
   ACKs, end TIME_WAIT. True while there are connections: call it again
   within 10 ms. */
bool tcp_tick(void);

/* Print every connection, a line each: tcp LOCAL REMOTE STATE UNREAD UNSENT.
   With `details`, also how each does, and the totals. */
void tcp_list(bool details);
