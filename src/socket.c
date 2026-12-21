#include "socket.h"
#include "tcp.h"
#include "udp.h"
#include "e1000e.h"
#include "heap.h"
#include "lock.h"
#include "string.h"
#include "thread.h"
#include "timer.h"
#include <inos/abi.h>

#define QUEUE_LENGTH 8              /* UDP datagrams kept until a program reads them */

struct datagram {
    ip_addr from;
    uint16_t from_port;
    uint16_t length;
    uint8_t data[UDP_PAYLOAD_MAX];
};

struct socket {
    int type;                       /* SOCKET_TCP or SOCKET_UDP              */
    uint16_t port;                  /* our port, once bound (0: none yet)     */
    bool listening;                 /* TCP: socket_listen was called          */
    struct tcp_connection *connection;  /* TCP: after connect or accept       */
    uint64_t timeout_ms;            /* how long receive waits; 0: for ever    */
    /* UDP: datagrams that arrived and wait to be read. The net thread adds
       to the queue and the program takes from it, so a lock guards it. */
    struct lock lock;
    struct datagram *queue;
    size_t queue_start, queue_count;
    uint64_t dropped;               /* arrived while the queue was full       */
};

static uint16_t next_udp_port = 49152;  /* ports for unbound UDP sockets */

struct socket *socket_new(int type) {
    if (type != SOCKET_TCP && type != SOCKET_UDP) return NULL;
    struct socket *s = kmalloc(sizeof(*s));
    if (s == NULL) return NULL;
    memset(s, 0, sizeof(*s));
    s->type = type;
    if (type == SOCKET_UDP) {
        s->queue = kmalloc(QUEUE_LENGTH * sizeof(struct datagram));
        if (s->queue == NULL) {
            kfree(s);
            return NULL;
        }
    }
    return s;
}

/* ---- UDP -------------------------------------------------------------------------- */

/* On the net thread: keep a datagram for the program. When the queue is
   full the datagram is dropped, as UDP allows: nothing was promised. */
static void udp_arrived(void *context, ip_addr from, uint16_t from_port,
                        const uint8_t *data, size_t length) {
    struct socket *s = context;
    lock_acquire(&s->lock);
    if (s->queue_count == QUEUE_LENGTH) {
        s->dropped++;
    } else {
        struct datagram *d = &s->queue[(s->queue_start + s->queue_count) % QUEUE_LENGTH];
        d->from = from;
        d->from_port = from_port;
        d->length = (uint16_t)length;
        memcpy(d->data, data, length);
        s->queue_count++;
    }
    lock_release(&s->lock);
}

/* Give an unbound UDP socket a port of its own, as Unix does on the
   first sendto. */
static bool udp_pick_port(struct socket *s) {
    for (int tries = 0; tries < 100; tries++) {
        uint16_t port = next_udp_port;
        next_udp_port = next_udp_port == 65535 ? 49152 : next_udp_port + 1;
        if (udp_bind(port, udp_arrived, s)) {
            s->port = port;
            return true;
        }
    }
    return false;
}

/* ---- Both --------------------------------------------------------------------------- */

bool socket_bind(struct socket *s, uint16_t port) {
    if (s->port != 0 || s->connection != NULL || port == 0) return false;
    if (s->type == SOCKET_UDP && !udp_bind(port, udp_arrived, s)) return false;
    s->port = port;                 /* TCP: tcp_listen claims it in socket_listen */
    return true;
}

bool socket_listen(struct socket *s) {
    if (s->type != SOCKET_TCP || s->listening || s->port == 0) return false;
    s->listening = tcp_listen(s->port);
    return s->listening;
}

struct socket *socket_accept(struct socket *s, ip_addr *from, uint16_t *from_port) {
    if (!s->listening) return NULL;
    struct socket *new = socket_new(SOCKET_TCP);
    if (new == NULL) return NULL;
    new->connection = tcp_accept(s->port);
    new->port = s->port;
    tcp_peer(new->connection, from, from_port);
    return new;
}

bool socket_connect(struct socket *s, ip_addr to, uint16_t port) {
    if (s->type != SOCKET_TCP || s->connection != NULL || s->listening) return false;
    /* Keep the connection in the socket before waiting: if the program
       is killed meanwhile, socket_close still finds it and frees it. */
    s->connection = tcp_open(to, port);
    if (s->connection == NULL) return false;
    if (!tcp_wait_open(s->connection, 3000)) {
        tcp_close(s->connection);
        s->connection = NULL;
        return false;
    }
    return true;
}

int64_t socket_send(struct socket *s, const void *data, size_t length, ip_addr to, uint16_t port) {
    if (s->type == SOCKET_TCP) {
        if (s->connection == NULL) return -1;
        return tcp_write(s->connection, data, length) ? (int64_t)length : -1;
    }
    if (length > UDP_PAYLOAD_MAX || port == 0) return -1;
    if (s->port == 0 && !udp_pick_port(s)) return -1;
    uint8_t frame[FRAME_MAX];
    memcpy(frame + UDP_PAYLOAD_OFFSET, data, length);
    return udp_send(to, s->port, port, frame, length) ? (int64_t)length : -1;
}

int64_t socket_receive(struct socket *s, void *buffer, size_t size,
                       ip_addr *from, uint16_t *from_port) {
    if (s->type == SOCKET_TCP) {
        if (s->connection == NULL) return -1;
        return tcp_read(s->connection, buffer, size, s->timeout_ms);
    }
    if (s->port == 0) return -1;    /* nobody could send to it */
    uint64_t give_up = timer_ticks() + s->timeout_ms / 10;
    for (;;) {
        lock_acquire(&s->lock);
        if (s->queue_count > 0) {
            struct datagram *d = &s->queue[s->queue_start];
            size_t n = d->length < size ? d->length : size;
            memcpy(buffer, d->data, n);
            if (from != NULL) *from = d->from;
            if (from_port != NULL) *from_port = d->from_port;
            s->queue_start = (s->queue_start + 1) % QUEUE_LENGTH;
            s->queue_count--;
            lock_release(&s->lock);
            return (int64_t)n;
        }
        lock_release(&s->lock);
        if (s->timeout_ms != 0 && timer_ticks() >= give_up) return -1;
        /* As in tcp_read: a real kernel would sleep on a wait queue that
           udp_arrived wakes. We look again every 10 ms. */
        thread_sleep(10);
    }
}

int socket_poll(struct socket *s) {
    if (s->type == SOCKET_UDP) {
        lock_acquire(&s->lock);
        bool waiting = s->queue_count > 0;
        lock_release(&s->lock);
        return (waiting ? POLLIN : 0) | POLLOUT;    /* sending never waits */
    }
    if (s->listening) return tcp_accept_ready(s->port) ? POLLIN : 0;
    if (s->connection == NULL) return 0;            /* not connected yet */
    bool readable, writable, broken;
    tcp_ready(s->connection, &readable, &writable, &broken);
    int events = (readable ? POLLIN : 0) | (writable ? POLLOUT : 0);
    if (broken) events |= POLLERR | POLLHUP;
    return events;
}

void socket_set_timeout(struct socket *s, uint64_t ms) {
    s->timeout_ms = ms;
}

void socket_close(struct socket *s) {
    if (s->type == SOCKET_UDP) {
        /* After udp_unbind, udp_arrived can no longer run for this socket,
           so freeing the queue is safe. */
        if (s->port != 0) udp_unbind(s->port);
        kfree(s->queue);
    } else {
        if (s->connection != NULL) tcp_close(s->connection);
        if (s->listening) tcp_unlisten(s->port);
    }
    kfree(s);
}
