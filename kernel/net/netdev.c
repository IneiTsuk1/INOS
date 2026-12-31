#include <stddef.h>
#include "netdev.h"
#include "devices.h"
#include "string.h"

static struct netdev *card;             /* set once */
static uint64_t bytes_sent, bytes_received;

/* NULL: none, or it was cut off. */
static struct netdev *working(void) {
    struct netdev *n = __atomic_load_n(&card, __ATOMIC_ACQUIRE);
    return n && !__atomic_load_n(&n->lost, __ATOMIC_ACQUIRE) ? n : NULL;
}

bool netdev_add(struct netdev *n) {
    struct netdev *none = NULL;
    if (n->queues < 1 || n->queues > NETDEV_MAX_QUEUES) return false;
    return __atomic_compare_exchange_n(&card, &none, n, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

void netdev_lost(struct netdev *n) {
    __atomic_store_n(&n->lost, true, __ATOMIC_RELEASE);
    devices_changed();
}

bool netdev_present(void) {
    return working() != NULL;
}

const char *netdev_model(void) {
    const struct netdev *n = working();
    return n ? n->model : NULL;
}

int netdev_queues(void) {
    const struct netdev *n = working();
    return n ? n->queues : 0;
}

void netdev_mac(uint8_t mac[6]) {
    const struct netdev *n = working();
    if (n) memcpy(mac, n->mac, 6);
    else memset(mac, 0, 6);
}

bool netdev_link_up(void) {
    struct netdev *n = working();
    return n && n->ops->link_up(n);
}

void netdev_accept_multicast(const uint8_t mac[6]) {
    struct netdev *n = working();
    if (n) n->ops->accept_multicast(n, mac);
}

bool netdev_send(struct packet *p) {
    struct netdev *n = working();
    if (n && p->length <= FRAME_MAX) {
        uint32_t length = p->length;        /* the driver takes the packet */
        bool ok = n->ops->send(n, p);
        if (ok) __atomic_add_fetch(&bytes_sent, length, __ATOMIC_RELAXED);
        return ok;
    }
    packet_free(p);
    return false;
}

/* The net threads go on after a card is lost: there is just nothing to receive. */
int netdev_receive(int queue, void (*deliver)(struct packet *p)) {
    struct netdev *n = working();
    return n ? n->ops->receive(n, queue, deliver) : 0;
}

void netdev_received(const struct packet *p) {
    __atomic_add_fetch(&bytes_received, p->length, __ATOMIC_RELAXED);
}

void netdev_traffic(uint64_t *sent, uint64_t *received) {
    *sent = __atomic_load_n(&bytes_sent, __ATOMIC_RELAXED);
    *received = __atomic_load_n(&bytes_received, __ATOMIC_RELAXED);
}

bool netdev_receive_done(int queue) {
    struct netdev *n = working();
    return n == NULL || n->ops->receive_done(n, queue);
}

void netdev_stats(struct netdev_stats *out) {
    struct netdev *n = __atomic_load_n(&card, __ATOMIC_ACQUIRE);
    memset(out, 0, sizeof(*out));
    if (n) n->ops->stats(n, out);       /* also of one that was lost: it only counts in memory */
}
