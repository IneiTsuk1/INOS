#include "socket.h"
#include "tcp.h"
#include "udp.h"
#include "heap.h"
#include "lock.h"
#include "packet.h"
#include "poll.h"
#include "string.h"
#include "thread.h"
#include "tsc.h"
#include <inos/abi.h>
#include <inos/errno.h>

#define QUEUE_LENGTH 128            /* UDP datagrams kept until a program reads them */
#define CONNECT_MS 3000

struct socket {
    int type;                       /* SOCKET_TCP or SOCKET_UDP              */
    uint16_t port;                  /* our port, once bound (0: none yet)     */
    bool listening;                 /* TCP: socket_listen was called          */
    bool nodelay;                   /* TCP: for the connection to come        */
    struct tcp_connection *connection;  /* TCP: after connect or accept       */
    uint64_t timeout_ms;            /* how long receive waits; 0: for ever    */
    /* UDP: datagrams that arrived and wait to be read, in the packets they
       came in. A net thread adds to the queue and the program takes from it,
       so a lock guards all of this. */
    struct lock lock;
    struct datagram *first, *last;
    uint32_t queued;
    struct wait_queue waiters;
    bool broadcast;
    bool connected;                 /* only to and from `peer`                */
    struct net_addr peer;
    uint16_t peer_port;
    uint64_t dropped;               /* arrived while the queue was full       */
};

/* Who sent a datagram: kept at the end of its packet's buffer, after the
   data, so that it needs no memory of its own. */
struct datagram {
    struct datagram *next;
    struct packet *packet;
    struct net_addr from;
    uint16_t from_port;
};

struct socket *socket_new(int type) {
    if (type != SOCKET_TCP && type != SOCKET_UDP) return NULL;
    struct socket *s = kmalloc(sizeof(*s));
    if (s == NULL) return NULL;
    memset(s, 0, sizeof(*s));
    s->type = type;
    return s;
}

/* ---- UDP -------------------------------------------------------------------------- */

/* On a net thread: keep a datagram for the program. When the queue is
   full the datagram is dropped, as UDP allows: nothing was promised. */
static bool udp_arrived(void *context, struct net_addr from, uint16_t from_port, struct packet *p) {
    struct socket *s = context;
    /* There is always room: the buffer has 2 KiB, a datagram at most 1472 bytes. */
    struct datagram *d = (struct datagram *)(((uintptr_t)(p->buffer + PACKET_BUFFER) - sizeof(*d)) & ~(uintptr_t)15);
    if (p->data + p->length > (uint8_t *)d) return false;
    d->next = NULL;
    d->packet = p;
    d->from = from;
    d->from_port = from_port;
    lock_acquire(&s->lock);
    bool keep = s->queued < QUEUE_LENGTH &&
                (!s->connected || (addr_equal(from, s->peer) && from_port == s->peer_port));
    if (keep) {
        if (s->first == NULL) s->first = d;
        else s->last->next = d;
        s->last = d;
        s->queued++;
        wait_queue_wake_all(&s->waiters);
    } else {
        s->dropped++;
    }
    lock_release(&s->lock);
    if (keep) poll_notify();
    return keep;
}

/* Give an unbound UDP socket a port of its own, as Unix does on the
   first sendto. */
static bool udp_pick_port(struct socket *s) {
    lock_acquire(&s->lock);
    bool ok = s->port != 0;
    lock_release(&s->lock);
    if (ok) return true;
    uint16_t port = udp_bind_any(udp_arrived, s);
    if (port == 0) return false;
    lock_acquire(&s->lock);
    ok = s->port == 0;                          /* another thread may have been quicker */
    if (ok) s->port = port;
    lock_release(&s->lock);
    if (!ok) udp_unbind(port);
    return true;
}

static int64_t udp_receive_one(struct socket *s, void *buffer, size_t size, struct net_addr *from,
                               uint16_t *from_port, bool nonblock) {
    struct thread *me = thread_current();
    uint64_t until = s->timeout_ms ? tsc_now() + ns_to_tsc(s->timeout_ms * 1000000) : 0;
    int64_t result = 0;
    lock_acquire(&s->lock);
    while (s->first == NULL) {
        uint64_t now = tsc_now();
        if (nonblock) result = -EAGAIN;
        else if (until != 0 && now >= until) result = -ETIMEDOUT;
        if (result) break;
        uint64_t left = until ? tsc_to_us(until - now) * 1000 + 1000 : 1000000000ull;
        wait_queue_add(&s->waiters, me);
        me->interruptible = true;
        lock_release(&s->lock);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);        /* pairs with thread_kill's check */
        if (!thread_interrupted()) thread_block_timeout(left);
        me->interruptible = false;
        lock_acquire(&s->lock);
        wait_queue_remove(&s->waiters, me);
        if (s->first == NULL && thread_interrupted()) {
            result = -EINTR;
            break;
        }
    }
    struct datagram *d = result ? NULL : s->first;
    if (d != NULL) {
        s->first = d->next;
        s->queued--;
    }
    lock_release(&s->lock);
    if (d == NULL) return result;
    size_t n = d->packet->length < size ? d->packet->length : size;
    memcpy(buffer, d->packet->data, n);
    if (from != NULL) *from = d->from;
    if (from_port != NULL) *from_port = d->from_port;
    packet_free(d->packet);
    return (int64_t)n;
}

static int64_t udp_send_one(struct socket *s, const void *data, size_t length, struct net_addr to,
                            uint16_t port) {
    if (port == 0) {
        if (!s->connected) return -EDESTADDRREQ;
        to = s->peer;
        port = s->peer_port;
    }
    size_t most = addr_is_v4(to) ? UDP_PAYLOAD_MAX : UDP_PAYLOAD_MAX - 20;
    if (length > most) return -EMSGSIZE;
    /* A program should not reach every machine by accident (as on Unix). */
    if (net_is_broadcast(to) && !s->broadcast) return -EACCES;
    if (!udp_pick_port(s)) return -EADDRINUSE;
    struct packet *p = udp_packet(data, length);
    if (p == NULL) return -ENOMEM;
    return udp_send(to, s->port, port, p) ? (int64_t)length : -ENETUNREACH;
}

/* ---- Both --------------------------------------------------------------------------- */

int64_t socket_bind(struct socket *s, uint16_t port) {
    if (s->port != 0 || s->connection != NULL) return -EINVAL;
    if (s->type == SOCKET_UDP) {
        if (port == 0) return udp_pick_port(s) ? 0 : -EADDRINUSE;
        if (!udp_bind(port, udp_arrived, s)) return -EADDRINUSE;
    } else if (port == 0) {
        return -EINVAL;
    }
    s->port = port;                 /* TCP: tcp_listen claims it in socket_listen */
    return 0;
}

int64_t socket_listen(struct socket *s) {
    if (s->type != SOCKET_TCP) return -EOPNOTSUPP;
    if (s->listening || s->connection != NULL || s->port == 0) return -EINVAL;
    s->listening = tcp_listen(s->port);
    return s->listening ? 0 : -EADDRINUSE;
}

int64_t socket_accept(struct socket *s, bool nonblock, struct socket **out) {
    if (!s->listening) return -EINVAL;
    struct socket *new = socket_new(SOCKET_TCP);
    if (new == NULL) return -ENOMEM;
    int64_t error = tcp_accept(s->port, nonblock, s->timeout_ms, &new->connection);
    if (error) {
        kfree(new);
        return error;
    }
    new->port = s->port;
    *out = new;
    return 0;
}

int64_t socket_connect(struct socket *s, struct net_addr to, uint16_t port, bool nonblock) {
    if (s->type == SOCKET_UDP) {
        if (port == 0) return -EINVAL;
        if (!udp_pick_port(s)) return -EADDRINUSE;
        lock_acquire(&s->lock);
        s->peer = to;
        s->peer_port = port;
        s->connected = true;
        lock_release(&s->lock);
        return 0;
    }
    if (s->listening) return -EINVAL;
    if (s->connection != NULL) return tcp_status(s->connection) == -EINPROGRESS ? -EALREADY : -EISCONN;
    /* Keep the connection in the socket before waiting: if the program
       is killed meanwhile, socket_close still finds it and frees it. */
    struct tcp_connection *c;
    int64_t error = tcp_open(to, port, &c);
    if (error) return error;
    if (s->nodelay) tcp_set_nodelay(c, true);
    s->connection = c;
    if (nonblock) return -EINPROGRESS;
    error = tcp_wait_open(c, CONNECT_MS);
    if (error) {
        s->connection = NULL;
        tcp_close(c);
    }
    return error;
}

bool socket_is_stream(const struct socket *s) { return s->type == SOCKET_TCP; }

int64_t socket_send(struct socket *s, const void *data, size_t length, struct net_addr to, uint16_t port,
                    bool nonblock, bool more) {
    if (s->type == SOCKET_UDP) return udp_send_one(s, data, length, to, port);
    if (s->connection == NULL) return -ENOTCONN;
    return tcp_write(s->connection, data, length, nonblock, more);
}

int64_t socket_receive(struct socket *s, void *buffer, size_t size, struct net_addr *from,
                       uint16_t *from_port, bool nonblock) {
    if (s->type == SOCKET_TCP) {
        if (s->connection == NULL) return -ENOTCONN;
        if (from != NULL) tcp_peer(s->connection, from, from_port);
        return tcp_read(s->connection, buffer, size, nonblock, s->timeout_ms);
    }
    if (s->port == 0) return -EINVAL;           /* nobody could send to it */
    return udp_receive_one(s, buffer, size, from, from_port, nonblock);
}

int socket_poll(struct socket *s) {
    if (s->type == SOCKET_UDP) {
        lock_acquire(&s->lock);
        bool waiting = s->first != NULL;
        lock_release(&s->lock);
        return (waiting ? POLLIN : 0) | POLLOUT;    /* sending never waits */
    }
    if (s->listening) return tcp_accept_ready(s->port) ? POLLIN : 0;
    if (s->connection == NULL) return 0;            /* not connected yet */
    bool readable, writable, broken;
    tcp_ready(s->connection, &readable, &writable, &broken);
    int events = (readable ? POLLIN : 0) | (writable ? POLLOUT : 0);
    if (broken) events |= POLLERR | POLLHUP | POLLOUT;      /* a write fails at once */
    return events;
}

void socket_set_timeout(struct socket *s, uint64_t ms) {
    s->timeout_ms = ms;
}

int64_t socket_set_option(struct socket *s, int level, int option, int value) {
    if (level == SOL_SOCKET && option == SO_BROADCAST) {
        s->broadcast = value != 0;
        return 0;
    }
    if (level == IPPROTO_TCP && option == TCP_NODELAY && s->type == SOCKET_TCP) {
        s->nodelay = value != 0;
        if (s->connection != NULL) tcp_set_nodelay(s->connection, value != 0);
        return 0;
    }
    return -ENOPROTOOPT;
}

int64_t socket_get_option(struct socket *s, int level, int option, int *value) {
    if (level == SOL_SOCKET && option == SO_BROADCAST) {
        *value = s->broadcast;
    } else if (level == SOL_SOCKET && option == SO_TYPE) {
        *value = s->type;
    } else if (level == SOL_SOCKET && option == SO_ERROR) {
        int64_t status = s->connection != NULL ? tcp_status(s->connection) : 0;
        *value = status == -EINPROGRESS ? 0 : (int)-status;
    } else if (level == IPPROTO_TCP && option == TCP_NODELAY && s->type == SOCKET_TCP) {
        *value = s->nodelay;
    } else {
        return -ENOPROTOOPT;
    }
    return 0;
}

int64_t socket_shutdown(struct socket *s, int how) {
    if (how != SHUT_WR && how != SHUT_RDWR) return how == SHUT_RD ? -EOPNOTSUPP : -EINVAL;
    if (s->connection == NULL) return -ENOTCONN;
    return tcp_shutdown(s->connection);
}

int64_t socket_name(struct socket *s, bool other, struct net_addr *address, uint16_t *port) {
    if (s->connection != NULL) {
        if (other) tcp_peer(s->connection, address, port);
        else tcp_local(s->connection, address, port);
        return 0;
    }
    if (other) {
        if (!s->connected) return -ENOTCONN;
        *address = s->peer;
        *port = s->peer_port;
        return 0;
    }
    *address = addr_v4(0);                      /* any of our addresses */
    *port = s->port;
    return 0;
}

void socket_close(struct socket *s) {
    if (s->type == SOCKET_UDP) {
        /* After udp_unbind, udp_arrived can no longer run for this socket,
           so freeing the queue is safe. */
        if (s->port != 0) udp_unbind(s->port);
        while (s->first != NULL) {
            struct datagram *d = s->first;
            s->first = d->next;
            packet_free(d->packet);
        }
    } else {
        if (s->connection != NULL) tcp_close(s->connection);
        if (s->listening) tcp_unlisten(s->port);
    }
    kfree(s);
}
