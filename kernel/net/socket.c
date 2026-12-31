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
#define CONNECT_MS 8000             /* our SYN goes out at 0, 1, 3 and 7 s: time for each to be answered */

/* A TCP connection, and how many use it: the socket it belongs to, and each
   call under way. A failed connect takes it away from the socket while other
   threads may be in the middle of a read or a write on it. Closed when the
   last lets go, for tcp.c gives its place to someone else then. */
struct link {
    struct tcp_connection *tcp;
    int refs;                       /* guarded by the socket's lock           */
};

struct socket {
    int type;                       /* SOCKET_TCP or SOCKET_UDP              */
    /* `lock` guards everything from here on that changes: a program's threads
       may be in several calls on one socket at once. */
    bool binding;                   /* a thread is claiming a port for it     */
    uint16_t port;                  /* our port, once bound (0: none yet)     */
    bool listening;                 /* TCP: socket_listen was called          */
    bool nodelay;                   /* TCP: for the connection to come        */
    struct link *link;              /* TCP: after connect or accept           */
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

/* ---- Who uses the connection ------------------------------------------------------ */

static struct link *new_link(struct tcp_connection *c) {
    struct link *l = kmalloc(sizeof(*l));
    if (l != NULL) *l = (struct link){ .tcp = c, .refs = 1 };
    return l;
}

/* The socket's connection, for one call, or NULL if it has none: link_put. */
static struct link *link_get(struct socket *s) {
    lock_acquire(&s->lock);
    struct link *l = s->link;
    if (l != NULL) l->refs++;
    lock_release(&s->lock);
    return l;
}

static void link_put(struct socket *s, struct link *l) {
    if (l == NULL) return;
    lock_acquire(&s->lock);
    bool last = --l->refs == 0;
    lock_release(&s->lock);
    if (!last) return;
    tcp_close(l->tcp);
    kfree(l);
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
    if (s->type == SOCKET_TCP && port == 0) return -EINVAL;
    /* One thread at a time, or a port that two of them claimed would outlive
       the socket: it knows only one. */
    lock_acquire(&s->lock);
    bool may = s->port == 0 && s->link == NULL && !s->binding;
    if (may) s->binding = true;
    lock_release(&s->lock);
    if (!may) return -EINVAL;
    /* TCP: tcp_listen claims the port in socket_listen. */
    bool ok = s->type == SOCKET_TCP || (port == 0 ? udp_pick_port(s) : udp_bind(port, udp_arrived, s));
    bool twice = false;
    lock_acquire(&s->lock);
    if (ok && port != 0) {
        twice = s->port != 0;                   /* a sendto picked one meanwhile */
        if (!twice) s->port = port;
    }
    s->binding = false;
    lock_release(&s->lock);
    if (twice) udp_unbind(port);
    return twice ? -EINVAL : ok ? 0 : -EADDRINUSE;
}

int64_t socket_listen(struct socket *s) {
    if (s->type != SOCKET_TCP) return -EOPNOTSUPP;
    lock_acquire(&s->lock);
    bool may = !s->listening && s->link == NULL && s->port != 0 && !s->binding;
    if (may) s->binding = true;
    lock_release(&s->lock);
    if (!may) return -EINVAL;
    bool ok = tcp_listen(s->port);
    lock_acquire(&s->lock);
    s->listening = ok;
    s->binding = false;
    lock_release(&s->lock);
    return ok ? 0 : -EADDRINUSE;
}

int64_t socket_accept(struct socket *s, bool nonblock, struct socket **out) {
    if (!s->listening) return -EINVAL;
    struct socket *new = socket_new(SOCKET_TCP);
    if (new == NULL) return -ENOMEM;
    struct tcp_connection *c;
    int64_t error = tcp_accept(s->port, nonblock, s->timeout_ms, &c);
    if (error == 0 && (new->link = new_link(c)) == NULL) {
        tcp_close(c);
        error = -ENOMEM;
    }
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
    struct link *l = link_get(s);
    if (l != NULL) {
        bool opening = tcp_status(l->tcp) == -EINPROGRESS;
        link_put(s, l);
        return opening ? -EALREADY : -EISCONN;
    }
    struct tcp_connection *c;
    int64_t error = tcp_open(to, port, &c);
    if (error) return error;
    l = new_link(c);
    if (l == NULL) {
        tcp_close(c);
        return -ENOMEM;
    }
    /* Keep the connection in the socket before waiting: if the program
       is killed meanwhile, socket_close still finds it and frees it. */
    lock_acquire(&s->lock);
    bool busy = s->link != NULL, listens = s->listening || s->binding;
    if (!busy && !listens) {
        s->link = l;
        l->refs++;                              /* the socket's, and ours */
    }
    bool nodelay = s->nodelay;
    lock_release(&s->lock);
    if (busy || listens) {                      /* another thread was quicker */
        link_put(s, l);
        return busy ? -EALREADY : -EINVAL;
    }
    if (nodelay) tcp_set_nodelay(c, true);
    error = nonblock ? -EINPROGRESS : tcp_wait_open(c, CONNECT_MS);
    if (error && !nonblock) {
        lock_acquire(&s->lock);
        s->link = NULL;                         /* connect may be tried again */
        l->refs--;                              /* the socket's; ours is left */
        lock_release(&s->lock);
    }
    link_put(s, l);
    return error;
}

bool socket_is_stream(const struct socket *s) { return s->type == SOCKET_TCP; }

int64_t socket_send(struct socket *s, const void *data, size_t length, struct net_addr to, uint16_t port,
                    bool nonblock, bool more) {
    if (s->type == SOCKET_UDP) return udp_send_one(s, data, length, to, port);
    struct link *l = link_get(s);
    if (l == NULL) return -ENOTCONN;
    int64_t n = tcp_write(l->tcp, data, length, nonblock, more);
    link_put(s, l);
    return n;
}

int64_t socket_receive(struct socket *s, void *buffer, size_t size, struct net_addr *from,
                       uint16_t *from_port, bool nonblock) {
    if (s->type == SOCKET_TCP) {
        struct link *l = link_get(s);
        if (l == NULL) return -ENOTCONN;
        if (from != NULL) tcp_peer(l->tcp, from, from_port);
        int64_t n = tcp_read(l->tcp, buffer, size, nonblock, s->timeout_ms);
        link_put(s, l);
        return n;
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
    struct link *l = link_get(s);
    if (l == NULL) return 0;                        /* not connected yet */
    bool readable, writable, broken;
    tcp_ready(l->tcp, &readable, &writable, &broken);
    link_put(s, l);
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
        struct link *l = link_get(s);
        if (l != NULL) tcp_set_nodelay(l->tcp, value != 0);
        link_put(s, l);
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
        struct link *l = link_get(s);
        int64_t status = l != NULL ? tcp_status(l->tcp) : 0;
        link_put(s, l);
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
    struct link *l = link_get(s);
    if (l == NULL) return -ENOTCONN;
    int64_t result = tcp_shutdown(l->tcp);
    link_put(s, l);
    return result;
}

int64_t socket_name(struct socket *s, bool other, struct net_addr *address, uint16_t *port) {
    struct link *l = link_get(s);
    if (l != NULL) {
        if (other) tcp_peer(l->tcp, address, port);
        else tcp_local(l->tcp, address, port);
        link_put(s, l);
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
        link_put(s, s->link);                   /* the last: no call is under way */
        if (s->listening) tcp_unlisten(s->port);
    }
    kfree(s);
}
