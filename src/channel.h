#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "inos/abi.h"

/* Channels: how programs talk to a server on the same machine, such as
   the display server. A channel has two ends. What one end sends, the
   other receives, as whole messages (never half of one, or two in one),
   and a message can carry an open file with it, such as shared memory.

   A server listens on a name ("/display"); connecting to the name makes a
   channel, and accept gives the server its end. The system calls are in
   sys_ipc.c: this file knows nothing of descriptors, and an open file in
   a message is only a pointer to it. */

struct channel;
struct listener;

struct channel_message {
    struct channel_message *next;
    void *file;                     /* the open file it carries, or NULL */
    uint32_t length;
    uint8_t data[];
};

/* What to do with the file of a message nobody will receive. It must not
   sleep. */
typedef void (*channel_drop_file)(void *file);

/* Listen on `name` (a '/' and up to 30 more characters, none a '/').
   0, -EINVAL, -EADDRINUSE or -ENOMEM. */
int64_t channel_listen(const char *name, const struct channel_peer *me, struct listener **out);

/* Connect to `name`: *out is a new channel, and we are its side 0. `app` is the
   folder of the app that we are, or "" (less than PATH_MAX characters). It can be
   sent on at once, before the server accepts it. -ECONNREFUSED if nobody
   listens, -EAGAIN if too many wait to be accepted. */
int64_t channel_connect(const char *name, const struct channel_peer *me, const char *app, struct channel **out);

/* Does anyone listen on `name`? */
bool channel_listening(const char *name);

/* The next channel somebody connected: we are its side 1. Waits, unless
   `nonblock` (-EAGAIN). -EINTR if a signal came. */
int64_t channel_accept(struct listener *l, bool nonblock, struct channel **out);

/* Send a message (from kmalloc). On success it belongs to the channel.
   Waits while the other side has too many unread, unless `nonblock`
   (-EAGAIN). -EPIPE if the other side is closed. */
int64_t channel_send(struct channel *c, int side, struct channel_message *m, bool nonblock);

/* Take the next message, at most `size` bytes long: the caller frees it.
   *out is NULL if the other side is closed and everything was read.
   -EMSGSIZE if it is longer (it stays), -EAGAIN, -EINTR. */
int64_t channel_receive(struct channel *c, int side, uint32_t size, bool nonblock,
                        struct channel_message **out);

/* Who has the other side. */
void channel_get_peer(struct channel *c, int side, struct channel_peer *out);

/* The folder of the app that connected, when it did, or "". */
const char *channel_app(const struct channel *c);

/* Close one side, or stop listening. Never sleeps. */
void channel_close(struct channel *c, int side, channel_drop_file drop);
void channel_stop_listening(struct listener *l, channel_drop_file drop);

/* For poll: POLL bits. */
int channel_poll(struct channel *c, int side);
int channel_listener_poll(struct listener *l);
