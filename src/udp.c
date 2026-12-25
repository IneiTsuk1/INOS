#include "udp.h"
#include "lock.h"
#include "packet.h"
#include "random.h"
#include "string.h"

/* ---- Ports -------------------------------------------------------------------- */

#define MAX_BINDINGS 64

static struct {
    uint16_t port;                  /* 0: free slot */
    udp_handler handler;
    void *context;                  /* passed to the handler (step 51) */
} bindings[MAX_BINDINGS];
static struct lock bindings_lock;
LOCK_STATS(udp, &bindings_lock, "udp");

bool udp_bind(uint16_t port, udp_handler handler, void *context) {
    if (port == 0) return false;
    lock_acquire(&bindings_lock);
    int free_slot = -1;
    for (int i = 0; i < MAX_BINDINGS; i++) {
        if (bindings[i].port == port) free_slot = -2;          /* taken */
        if (bindings[i].port == 0 && free_slot == -1) free_slot = i;
    }
    if (free_slot >= 0) {
        bindings[free_slot].handler = handler;
        bindings[free_slot].context = context;
        bindings[free_slot].port = port;
    }
    lock_release(&bindings_lock);
    return free_slot >= 0;
}

uint16_t udp_bind_any(udp_handler handler, void *context) {
    for (int tries = 0; tries < 100; tries++) {
        uint16_t port = (uint16_t)(49152 + random_u64() % 16384);
        if (udp_bind(port, handler, context)) return port;
    }
    return 0;
}

void udp_unbind(uint16_t port) {
    lock_acquire(&bindings_lock);
    for (int i = 0; i < MAX_BINDINGS; i++) {
        if (bindings[i].port == port) bindings[i].port = 0;
    }
    lock_release(&bindings_lock);
}

int udp_ports(uint16_t *ports, int most) {
    int count = 0;
    lock_acquire(&bindings_lock);
    for (int i = 0; i < MAX_BINDINGS && count < most; i++) {
        if (bindings[i].port != 0) ports[count++] = bindings[i].port;
    }
    lock_release(&bindings_lock);
    return count;
}

/* ---- Sending and receiving ---------------------------------------------------- */

struct packet *udp_packet(const void *data, size_t length) {
    if (length > UDP_PAYLOAD_MAX) return NULL;
    struct packet *p = packet_alloc();
    if (p != NULL) memcpy(packet_put(p, length), data, length);
    return p;
}

bool udp_send_from(struct net_addr from, struct net_addr to, uint16_t from_port, uint16_t to_port,
                   struct packet *p) {
    struct udp_header *h = packet_push(p, UDP_HEADER);
    h->source_port = htons(from_port);
    h->destination_port = htons(to_port);
    h->length = htons((uint16_t)p->length);
    net_checksum(p, __builtin_offsetof(struct udp_header, checksum),
                 net_pseudo_sum(from, to, IP_PROTOCOL_UDP, p->length));
    return net_send(from, to, IP_PROTOCOL_UDP, p);
}

bool udp_send(struct net_addr to, uint16_t from_port, uint16_t to_port, struct packet *p) {
    struct net_addr from = net_source(to);
    if (addr_is_zero(from)) {
        packet_free(p);
        return false;
    }
    return udp_send_from(from, to, from_port, to_port, p);
}

enum udp_result udp_receive(struct net_addr from, struct net_addr to, struct packet *p) {
    if (p->length < UDP_HEADER) return UDP_DONE;
    const struct udp_header *h = (const struct udp_header *)p->data;
    size_t udp_length = ntohs(h->length);
    if (udp_length < UDP_HEADER || udp_length > p->length) return UDP_DONE;
    p->length = (uint32_t)udp_length;
    /* 0 means "not computed", which only IPv4 allows. */
    if (h->checksum == 0 && !p->loopback ? !addr_is_v4(to)
                                         : !net_checksum_ok(p, net_pseudo_sum(from, to, IP_PROTOCOL_UDP, udp_length))) {
        return UDP_DONE;                        /* damaged on the way: just drop it */
    }
    uint16_t port = ntohs(h->destination_port), from_port = ntohs(h->source_port);
    enum udp_result result = UDP_NOBODY;
    /* The lock stays held while the handler runs (step 51): a program's
       socket may be closed and freed at any moment on another CPU, and
       udp_unbind has to wait for the lock, so it can never free a socket
       that a handler is still using. */
    lock_acquire(&bindings_lock);
    for (int i = 0; i < MAX_BINDINGS && result == UDP_NOBODY; i++) {
        if (bindings[i].port != port || port == 0) continue;
        packet_pull(p, UDP_HEADER);
        result = bindings[i].handler(bindings[i].context, from, from_port, p) ? UDP_KEPT : UDP_DONE;
    }
    lock_release(&bindings_lock);
    return result;
}

/* ---- The echo service (RFC 862) ------------------------------------------------ */

static uint64_t echoed;

static bool echo(void *context, struct net_addr from, uint16_t from_port, struct packet *p) {
    (void)context;
    /* Two echo services could send one datagram back and forth for ever. */
    if (from_port == 7) return false;
    struct packet *reply = udp_packet(p->data, p->length);
    if (reply != NULL && udp_send(from, 7, from_port, reply)) echoed++;
    return false;
}

void udp_echo_init(void) {
    udp_bind(7, echo, NULL);
}

uint64_t udp_echoed(void) {
    return echoed;
}
