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

/* A new socket of `type`, not yet connected or bound. NULL if the type is
   wrong or memory ran out. */
struct socket *socket_new(int type);

/* Choose our port. A TCP socket listens there once socket_listen is
   called; a UDP socket gets the datagrams sent to it from now on. */
bool socket_bind(struct socket *s, uint16_t port);

/* TCP: accept connections to the bound port from now on. */
bool socket_listen(struct socket *s);

/* TCP: wait for the next connection to a listening socket. Returns a new
   socket for it and says who it is from, or NULL. */
struct socket *socket_accept(struct socket *s, ip_addr *from, uint16_t *from_port);

/* TCP: open a connection, waiting up to 3 seconds for the handshake. */
bool socket_connect(struct socket *s, ip_addr to, uint16_t port);

/* Send `length` bytes. TCP: on the connection, and `to` is not used.
   UDP: as one datagram to `to`:`port`, from the bound port, or from a
   port picked now if there is none. Returns `length`, or -1. */
int64_t socket_send(struct socket *s, const void *data, size_t length, ip_addr to, uint16_t port);

/* Receive up to `size` bytes, waiting no longer than the socket's
   timeout. TCP: some bytes of the stream, 0 when it ended. UDP: one
   datagram (cut to `size`), and who sent it if `from` is not NULL.
   -1 if the time ran out or the connection broke. */
int64_t socket_receive(struct socket *s, void *buffer, size_t size,
                       ip_addr *from, uint16_t *from_port);

/* How long socket_receive waits, in milliseconds; 0 means for ever. */
void socket_set_timeout(struct socket *s, uint64_t ms);

/* What poll would see now: POLLIN, POLLOUT, POLLHUP, POLLERR bits
   (include/inos/abi.h). Never waits. */
int socket_poll(struct socket *s);

/* Close the socket and free it. Never waits, so the idle thread can call
   it for a program that ended with sockets still open. */
void socket_close(struct socket *s);
