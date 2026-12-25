#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "inos/abi.h"

/* Unix sockets: a two-way connection between programs on this machine. As a
   byte stream (SOCK_STREAM), or as whole messages (SOCK_SEQPACKET). A
   server binds a name, a path, and listens; others connect to it. Or
   unix_pair makes two that are connected already.

   Like channel.c, this file knows nothing of descriptors: the system calls
   are in syscall.c, and an open file that goes along with a message is only
   a pointer here. */

struct unix_socket;

/* What one send puts on its way. From kmalloc. */
struct unix_message {
    struct unix_message *next;
    void *file;                     /* the open file it carries, or NULL */
    uint32_t length;
    uint32_t taken;                 /* a stream: bytes read already */
    uint8_t data[];
};

/* What to do with the file of a message nobody will receive. It must not
   sleep. */
typedef void (*unix_drop_file)(void *file);

/* A new socket, not connected: SOCK_STREAM or SOCK_SEQPACKET. 0,
   -EPROTONOSUPPORT or -ENOMEM. */
int64_t unix_create(int type, struct unix_socket **out);

/* Two, connected to each other; SOCK_DGRAM is the same as SOCK_SEQPACKET here. */
int64_t unix_pair(int type, const struct unix_peer *me, struct unix_socket *out[2]);

/* Close it, and its name. Never sleeps. */
void unix_close(struct unix_socket *s, unix_drop_file drop);

/* Give it the name `path` (whole, from "/" on). Connecting to it needs write
   permission by that owner, group and mode. 0, -EADDRINUSE, -ENOMEM, or
   -EINVAL if it has a name or a connection. */
int64_t unix_bind(struct unix_socket *s, const char *path, uint32_t uid, uint32_t gid, uint16_t mode);

/* Let others connect to its name: at most `backlog` wait to be accepted. */
int64_t unix_listen(struct unix_socket *s, int backlog, const struct unix_peer *me);

/* The next connection. -EAGAIN (nonblock) or -EINTR, -EINVAL if it does not listen. */
int64_t unix_accept(struct unix_socket *s, bool nonblock, struct unix_socket **out);

/* Connect to the socket that listens on `path`, waiting while too many wait
   to be accepted. It can be sent on at once. -ENOENT: no such name;
   -ECONNREFUSED: it does not listen; -EPROTOTYPE: one of the other type;
   -EACCES, -EISCONN, -EINVAL, -EAGAIN, -EINTR, -ENOMEM. */
int64_t unix_connect(struct unix_socket *s, const char *path, const struct unix_peer *me, bool nonblock);

bool unix_is_stream(const struct unix_socket *s);

/* Send m, all of it or nothing: on 0 it belongs to the connection. Waits
   while the other end has much unread. -EPIPE if that reads no more,
   -ENOTCONN, -EAGAIN, -EINTR. */
int64_t unix_send(struct unix_socket *s, struct unix_message *m, bool nonblock);

/* Receive up to `size` bytes: how many, or 0 at the end. A stream gives what
   there is, but stops before a file; otherwise it is one message, and what
   does not fit is lost. `peek` leaves it all there. The file that came along
   goes in *file, and is the caller's. -ENOTCONN, -EAGAIN, -EINTR. */
int64_t unix_receive(struct unix_socket *s, void *buffer, uint32_t size, bool peek, bool nonblock,
                     void **file);

/* No more reading, writing, or both. 0 or -ENOTCONN. */
int64_t unix_shutdown(struct unix_socket *s, bool reading, bool writing);

/* Who made the other end: for a client, who called unix_listen. */
int64_t unix_get_peer(struct unix_socket *s, struct unix_peer *out);

/* For poll: POLL bits. */
int unix_poll(struct unix_socket *s);
