#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "net.h"

/* Sockets (step 51): the network, for user programs. A socket is what a
   file descriptor stands for after a program calls socket(). syscall.c
   checks the program's pointers and copies its data in and out; the
   calls here do the networking, with TCP (steps 49 and 50) and UDP
   (step 48) underneath. */

#define SOCKET_TCP 1                /* a byte stream: connect, or listen and accept */
#define SOCKET_UDP 2                /* single datagrams: sendto and recvfrom         */

struct socket;

/* Every call returns a negative errno when it fails. Those that can wait
   take `nonblock`: then they return -EAGAIN instead of waiting. A signal
   ends a wait with -EINTR. */

/* A new socket of `type`, not yet connected or bound. NULL if the type is
   wrong or memory ran out. */
struct socket *socket_new(int type);

/* Choose our port (0: any free one, UDP only). A TCP socket listens there
   once socket_listen is called; a UDP socket gets the datagrams sent to it
   from now on. */
int64_t socket_bind(struct socket *s, uint16_t port);

/* TCP: accept connections to the bound port from now on. */
int64_t socket_listen(struct socket *s);

/* TCP: wait for the next connection to a listening socket. *out is a new
   socket for it. */
int64_t socket_accept(struct socket *s, bool nonblock, struct socket **out);

/* TCP: open a connection, waiting up to 3 seconds for the handshake.
   With nonblock it returns -EINPROGRESS at once: poll says POLLOUT when it
   is done, and SO_ERROR how it went. UDP: send there, and only receive from
   there, from now on. */
int64_t socket_connect(struct socket *s, struct net_addr to, uint16_t port, bool nonblock);

/* TCP: bytes, in any pieces. UDP: whole datagrams. */
bool socket_is_stream(const struct socket *s);

/* Send `length` bytes, and return how many were taken. TCP: on the
   connection (`more`: as for tcp_write), and `to` is not used. UDP: as one datagram to `to`:`port`, or
   to where the socket is connected if `port` is 0; from the bound port, or
   from a port picked now if there is none. */
int64_t socket_send(struct socket *s, const void *data, size_t length, struct net_addr to, uint16_t port,
                    bool nonblock, bool more);

/* Receive up to `size` bytes, waiting no longer than the socket's
   timeout (then -ETIMEDOUT). TCP: some bytes of the stream, 0 when it
   ended. UDP: one datagram (cut to `size`), and who sent it if `from` is
   not NULL. */
int64_t socket_receive(struct socket *s, void *buffer, size_t size, struct net_addr *from,
                       uint16_t *from_port, bool nonblock);

/* How long accept and receive wait, in milliseconds; 0 means for ever. */
void socket_set_timeout(struct socket *s, uint64_t ms);

/* setsockopt and getsockopt (include/inos/abi.h has the options). */
int64_t socket_set_option(struct socket *s, int level, int option, int value);
int64_t socket_get_option(struct socket *s, int level, int option, int *value);

/* TCP: we will write no more (SHUT_WR), so the other side sees the end. */
int64_t socket_shutdown(struct socket *s, int how);

/* Our end of the socket, or the other one. */
int64_t socket_name(struct socket *s, bool other, struct net_addr *address, uint16_t *port);

/* What poll would see now: POLLIN, POLLOUT, POLLHUP, POLLERR bits
   (include/inos/abi.h). Never waits. */
int socket_poll(struct socket *s);

/* Close the socket and free it. Never waits, so the idle thread can call
   it for a program that ended with sockets still open. */
void socket_close(struct socket *s);
