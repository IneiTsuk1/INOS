/* Unix sockets: two-way connections between programs on this machine.
   socketpair is POSIX's. The others do what POSIX's socket, bind, listen,
   accept, connect, send, recv and shutdown do for AF_UNIX, and take a path
   where those take a struct sockaddr_un: the plain names still belong to the
   network calls (inos.h), which have shapes of their own. read, write,
   poll, dup, fcntl's O_NONBLOCK and close work as on any descriptor.

   A type is SOCK_STREAM (bytes) or SOCK_SEQPACKET (whole messages of up to
   UNIX_MESSAGE_MAX bytes), or'd with SOCK_NONBLOCK and SOCK_CLOEXEC. */
#pragma once
#include <stddef.h>
#include "sys/types.h"
#include "inos/abi.h"           /* SOCK_, SHUT_, MSG_, struct unix_peer */

/* Two sockets, connected to each other; SOCK_DGRAM works too. */
int socketpair(int domain, int type, int protocol, int fds[2]);

int unix_socket(int type);
/* No file appears at `path`, and there is nothing to unlink: the name goes
   when the socket is closed. Connecting to it needs write permission, by
   the caller's umask at this moment. */
int unix_bind(int s, const char *path);
int unix_listen(int s, int backlog);
int unix_accept(int s, int flags);      /* flags: SOCK_NONBLOCK, SOCK_CLOEXEC */
int unix_connect(int s, const char *path);

/* As write and read, with MSG_ flags. An open file can go along: `fd` to send
   one, or -1; on receiving, *fd is a new descriptor (FD_CLOEXEC set), or -1.
   Files, pipes, shared memory and eventfds can; sockets and channels cannot. */
ssize_t unix_send(int s, const void *data, size_t length, int flags, int fd);
ssize_t unix_receive(int s, void *buffer, size_t size, int flags, int *fd);

int unix_shutdown(int s, int how);      /* SHUT_RD, SHUT_WR or SHUT_RDWR */
int unix_peer(int s, struct unix_peer *peer);   /* who made the other end */
