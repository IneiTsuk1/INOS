#include "udp.h"
#include "e1000e.h"
#include "lock.h"
#include "string.h"

/* ---- Ports -------------------------------------------------------------------- */

#define MAX_BINDINGS 8

static struct {
    uint16_t port;                  /* 0: free slot */
    udp_handler handler;
    void *context;                  /* passed to the handler (step 51) */
} bindings[MAX_BINDINGS];
static struct lock bindings_lock;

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

void udp_unbind(uint16_t port) {
    lock_acquire(&bindings_lock);
    for (int i = 0; i < MAX_BINDINGS; i++) {
        if (bindings[i].port == port) bindings[i].port = 0;
    }
    lock_release(&bindings_lock);
}

/* Call the handler for `port`, if there is one. The lock stays held
   while it runs (step 51): a program's socket may be closed and freed at
   any moment on another CPU, and udp_unbind has to wait for the lock, so
   it can never free a socket that a handler is still using. */
static bool deliver(uint16_t port, ip_addr from, uint16_t from_port,
                    const uint8_t *data, size_t length) {
    bool found = false;
    lock_acquire(&bindings_lock);
    for (int i = 0; i < MAX_BINDINGS && !found; i++) {
        if (bindings[i].port == port) {
            bindings[i].handler(bindings[i].context, from, from_port, data, length);
            found = true;
        }
    }
    lock_release(&bindings_lock);
    return found;
}

/* ---- Sending and receiving ---------------------------------------------------- */

/* The UDP checksum also covers a "pseudo-header": both addresses, the
   protocol and the length. Its sum is where ip_checksum starts. */
static uint32_t pseudo_header(ip_addr from, ip_addr to, size_t udp_length) {
    return (from >> 16) + (from & 0xFFFF) + (to >> 16) + (to & 0xFFFF) +
           IP_PROTOCOL_UDP + (uint32_t)udp_length;
}

bool udp_send(ip_addr to, uint16_t from_port, uint16_t to_port, uint8_t *frame, size_t length) {
    if (length > UDP_PAYLOAD_MAX) return false;
    struct udp_header *h = (struct udp_header *)(frame + IP_PAYLOAD_OFFSET);
    size_t udp_length = UDP_HEADER + length;
    h->source_port = htons(from_port);
    h->destination_port = htons(to_port);
    h->length = htons(udp_length);
    h->checksum = 0;
    uint16_t sum = ip_checksum(h, udp_length, pseudo_header(net.address, to, udp_length));
    h->checksum = sum == 0 ? 0xFFFF : sum;         /* 0 would mean "none" */
    return ip_send(to, IP_PROTOCOL_UDP, frame, udp_length);
}

bool udp_receive(ip_addr from, ip_addr to, const uint8_t *data, size_t length) {
    if (length < UDP_HEADER) return true;
    const struct udp_header *h = (const struct udp_header *)data;
    size_t udp_length = ntohs(h->length);
    if (udp_length < UDP_HEADER || udp_length > length) return true;
    if (h->checksum != 0 && ip_checksum(data, udp_length, pseudo_header(from, to, udp_length)) != 0) {
        return true;                                /* damaged on the way: just drop it */
    }
    return deliver(ntohs(h->destination_port), from, ntohs(h->source_port),
                   data + UDP_HEADER, udp_length - UDP_HEADER);   /* false: nobody listening */
}

/* ---- The echo service (RFC 862) ------------------------------------------------ */

static uint64_t echoed;

static void echo(void *context, ip_addr from, uint16_t from_port,
                 const uint8_t *data, size_t length) {
    (void)context;
    uint8_t frame[FRAME_MAX];
    memcpy(frame + UDP_PAYLOAD_OFFSET, data, length);
    if (udp_send(from, 7, from_port, frame, length)) echoed++;
}

void udp_echo_init(void) {
    udp_bind(7, echo, NULL);
}

uint64_t udp_echoed(void) {
    return echoed;
}
