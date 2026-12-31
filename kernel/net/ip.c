#include "ip.h"
#include "ipv6.h"
#include "loopback.h"
#include "mutex.h"
#include "neighbour.h"
#include "udp.h"
#include "tcp.h"
#include "thread.h"
#include "timer.h"
#include "tsc.h"
#include "string.h"
#include "print.h"

/* Tell the sender of `p` (a whole IPv4 packet we received) that it could
   not be delivered: ICMP "destination unreachable" with this code (3: port
   unreachable). Step 48. */
#define ICMP_PORT_UNREACHABLE 3
static void icmp_unreachable(const struct packet *p, uint8_t code);

/* ---- IPv4 ---------------------------------------------------------------------- */

uint16_t ip_checksum(const void *data, size_t length, uint32_t start) {
    /* The sum is the same in either byte order, but for the order of its own
       two bytes (RFC 1071): so add 4 bytes at a time as they come, and swap
       the start instead. */
    typedef uint32_t __attribute__((may_alias, aligned(1))) word;
    const uint8_t *p = data;
    while (start >> 16) start = (start & 0xFFFF) + (start >> 16);
    uint64_t sum = htons((uint16_t)start);
    for (; length >= 4; length -= 4, p += 4) sum += *(const word *)p;
    if (length >= 2) {
        sum += (uint32_t)(p[0] | p[1] << 8);
        p += 2;
        length -= 2;
    }
    if (length > 0) sum += p[0];                            /* pad the last byte */
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);   /* fold the carries back in */
    return (uint16_t)~sum;
}

static uint16_t next_id;

static bool is_loopback(ip_addr a) { return a >> 24 == 127; }

ip_addr ip_source(ip_addr to) {
    if (to == 0) return 0;                      /* no such machine */
    return is_loopback(to) ? IP(127, 0, 0, 1) : net.address;
}

bool ip_send(ip_addr from, ip_addr to, uint8_t protocol, struct packet *p) {
    if (p->length > IP_PAYLOAD_MAX) {
        packet_free(p);
        return false;
    }
    struct ipv4_header *h = packet_push(p, IP_HEADER);
    h->version_length = 0x45;
    h->tos = 0;
    h->total_length = htons((uint16_t)p->length);
    h->id = htons(__atomic_fetch_add(&next_id, 1, __ATOMIC_RELAXED));
    h->fragment = htons(0x4000);                /* "don't fragment" */
    h->ttl = 64;
    h->protocol = protocol;
    h->checksum = 0;
    h->source = htonl(from);
    h->destination = htonl(to);
    h->checksum = ip_checksum(h, IP_HEADER, 0);
    if (is_loopback(to) || (to == net.address && to != 0)) return loopback_send(p, ETHERTYPE_IPV4);
    if (is_loopback(from)) {                    /* 127.0.0.1 must not leave this machine */
        packet_free(p);
        return false;
    }
    if (net_is_broadcast(addr_v4(to))) return ethernet_send(broadcast_mac, ETHERTYPE_IPV4, p);
    /* On our network we can reach `to` directly; anything else goes to
       the gateway, which passes it on. */
    bool local = (to & net.netmask) == (net.address & net.netmask);
    ip_addr hop = local ? to : net.gateway;
    if (net.address == 0 || hop == 0) {
        packet_free(p);
        return false;
    }
    return neighbour_send(addr_v4(hop), ETHERTYPE_IPV4, p);
}

static void icmp_receive(ip_addr from, ip_addr to, uint8_t ttl, const uint8_t *data, size_t length);

/* Is it a whole, undamaged packet for us? */
static bool acceptable(const struct packet *p, const struct ipv4_header *h) {
    if (p->length < IP_HEADER) return false;
    size_t header = (h->version_length & 0x0F) * 4;
    size_t total = ntohs(h->total_length);
    if ((h->version_length >> 4) != 4 || header < IP_HEADER || total < header || total > p->length) return false;
    if (ip_checksum(h, header, 0) != 0) return false;       /* a correct header sums to 0 */
    /* Pieces of a fragmented packet: "more fragments" set, or an offset.
       We do not put them back together. */
    if (ntohs(h->fragment) & 0x3FFF) return false;
    if (p->loopback) return true;
    ip_addr from = ntohl(h->source), to = ntohl(h->destination);
    if (is_loopback(from) || is_loopback(to)) return false; /* from outside: a forgery */
    /* While we have no address yet (DHCP, step 48), we take everything: the
       server's offer is for an address we don't have. */
    return net.address == 0 || to == net.address || net_is_broadcast(addr_v4(to));
}

void ip_receive(struct packet *p) {
    const struct ipv4_header *h = (const struct ipv4_header *)p->data;
    if (!acceptable(p, h)) {
        packet_free(p);
        return;
    }
    size_t header = (h->version_length & 0x0F) * 4;
    ip_addr from = ntohl(h->source), to = ntohl(h->destination);
    p->length = ntohs(h->total_length);         /* without what pads a short frame */
    packet_pull(p, header);
    switch (h->protocol) {
    case IP_PROTOCOL_ICMP:
        icmp_receive(from, to, h->ttl, p->data, p->length);
        break;
    case IP_PROTOCOL_UDP: {                                                       /* step 48 */
        enum udp_result result = udp_receive(addr_v4(from), addr_v4(to), p);
        if (result == UDP_KEPT) return;
        /* A closed port: say so, unless it was a broadcast that nobody
           here wanted (then nobody expects an answer). */
        if (result == UDP_NOBODY && !net_is_broadcast(addr_v4(to)) && net.address != 0) {
            packet_push(p, header);
            icmp_unreachable(p, ICMP_PORT_UNREACHABLE);
        }
        break;
    }
    case IP_PROTOCOL_TCP:                                                         /* step 49 */
        if (!net_is_broadcast(addr_v4(to))) tcp_receive(addr_v4(from), addr_v4(to), p);
        break;
    default: break;
    }
    packet_free(p);
}

/* ---- ICMP: echo requests and replies (ping), and errors ------------------------- */

#define ICMP_ECHO_REPLY   0
#define ICMP_UNREACHABLE  3
#define ICMP_ECHO_REQUEST 8
#define ICMP_TOO_BIG      4         /* a code of "unreachable" */

static uint64_t answered;

/* The one ping we are waiting for. Each has a number of its own, so that a
   late answer to the one before is not taken for this one's. */
static struct mutex ping_lock;
static uint16_t ping_number;
static struct {
    volatile bool waiting, replied;
    uint16_t sequence;
    struct net_addr to;
    uint8_t ttl;
} pending;

void icmp_ping_reply(struct net_addr from, const struct icmp_echo *e, uint8_t ttl) {
    if (ntohs(e->id) != PING_ID || !pending.waiting || !addr_equal(from, pending.to) ||
        ntohs(e->sequence) != pending.sequence) {
        return;
    }
    pending.ttl = ttl;
    __atomic_store_n(&pending.replied, true, __ATOMIC_RELEASE);
}

void icmp_problem(struct net_addr teller, struct net_addr from, struct net_addr to, uint8_t protocol,
                  const uint8_t *ports, uint8_t code, uint32_t mtu) {
    uint16_t from_port = (uint16_t)(ports[0] << 8 | ports[1]), to_port = (uint16_t)(ports[2] << 8 | ports[3]);
    if (mtu != 0) {
        if (protocol == IP_PROTOCOL_TCP) tcp_path_mtu(from, to, from_port, to_port, mtu);
        return;
    }
    char a[INET_TEXT];
    kprintf("icmp: %s says %s port %u is unreachable (code %u)\n", addr_text(teller, a),
            protocol == IP_PROTOCOL_UDP ? "UDP" : "a", to_port, code);
}

static void icmp_receive(ip_addr from, ip_addr to, uint8_t ttl, const uint8_t *data, size_t length) {
    if (length < sizeof(struct icmp_echo) || ip_checksum(data, length, 0) != 0) return;
    const struct icmp_echo *e = (const struct icmp_echo *)data;
    if (e->type == ICMP_ECHO_REQUEST && e->code == 0) {
        if (net.address == 0 && !is_loopback(to)) return;
        /* Send the same message back, with the type changed. */
        struct packet *p = packet_alloc();
        if (p == NULL) return;
        uint8_t *reply = packet_put(p, length);
        memcpy(reply, data, length);
        struct icmp_echo *r = (struct icmp_echo *)reply;
        r->type = ICMP_ECHO_REPLY;
        r->checksum = 0;
        r->checksum = ip_checksum(reply, length, 0);
        if (ip_send(is_loopback(to) ? to : net.address, from, IP_PROTOCOL_ICMP, p)) icmp_count_answer();
    } else if (e->type == ICMP_UNREACHABLE && length >= 8 + IP_HEADER + 4) {
        /* An error about a packet we sent: after 4 unused bytes comes that
           packet's IP header and its first 8 bytes. */
        const struct ipv4_header *ours = (const struct ipv4_header *)(data + 8);
        const uint8_t *ports = data + 8 + (ours->version_length & 0x0F) * 4;
        if (ports + 4 <= data + length) {
            uint32_t mtu = e->code != ICMP_TOO_BIG ? 0 : (uint32_t)(data[6] << 8 | data[7]);
            if (e->code == ICMP_TOO_BIG && mtu == 0) mtu = 576;     /* an old router: a size that always fits */
            icmp_problem(addr_v4(from), addr_v4(ntohl(ours->source)), addr_v4(ntohl(ours->destination)),
                         ours->protocol, ports, e->code, mtu);
        }
    } else if (e->type == ICMP_ECHO_REPLY) {
        icmp_ping_reply(addr_v4(from), e, ttl);
    }
}

static void icmp_unreachable(const struct packet *packet, uint8_t code) {
    const struct ipv4_header *h = (const struct ipv4_header *)packet->data;
    size_t header = (h->version_length & 0x0F) * 4;
    size_t quoted = header + 8 < packet->length ? header + 8 : packet->length;    /* header + 8 bytes */
    struct packet *p = packet_alloc();
    if (p == NULL) return;
    uint8_t *data = packet_put(p, 8 + quoted);
    memset(data, 0, 8);                         /* checksum, then 4 unused bytes */
    data[0] = ICMP_UNREACHABLE;
    data[1] = code;
    memcpy(data + 8, h, quoted);
    uint16_t checksum = ip_checksum(data, 8 + quoted, 0);
    memcpy(data + 2, &checksum, 2);
    ip_send(ntohl(h->destination), ntohl(h->source), IP_PROTOCOL_ICMP, p);
}

uint64_t icmp_answered(void) {
    return answered;
}

void icmp_count_answer(void) {
    __atomic_add_fetch(&answered, 1, __ATOMIC_RELAXED);
}

static int64_t ping_once(struct net_addr to, uint16_t sequence, uint64_t ms, uint8_t *ttl) {
    struct net_addr from = net_source(to);
    struct packet *p = addr_is_zero(from) ? NULL : packet_alloc();
    if (p == NULL) return -1;
    size_t length = sizeof(struct icmp_echo) + PING_DATA;
    uint8_t *data = packet_put(p, length);
    struct icmp_echo *e = (struct icmp_echo *)data;
    bool v4 = addr_is_v4(to);
    e->type = v4 ? ICMP_ECHO_REQUEST : ICMPV6_ECHO_REQUEST;
    e->code = 0;
    e->checksum = 0;
    e->id = htons(PING_ID);
    e->sequence = htons(sequence);
    for (int i = 0; i < PING_DATA; i++) data[sizeof(*e) + i] = 'a' + i % 26;
    e->checksum = ip_checksum(data, length, v4 ? 0 : net_pseudo_sum(from, to, IP_PROTOCOL_ICMPV6, length));

    pending.to = to;
    pending.sequence = sequence;
    pending.replied = false;
    pending.waiting = true;
    uint64_t start = tsc_now();
    int64_t result = -1;
    if (net_send(from, to, v4 ? IP_PROTOCOL_ICMP : IP_PROTOCOL_ICMPV6, p)) {
        uint64_t give_up = timer_ticks() + ms / 10;
        /* Watch closely for the first 50 ms: a near reply comes far
           quicker than one 10 ms timer tick, and sleeping would add up to
           a tick to the time we measure. After that, sleep between looks. */
        while (!__atomic_load_n(&pending.replied, __ATOMIC_ACQUIRE) && timer_ticks() < give_up) {
            if (tsc_to_us(tsc_now() - start) < 50000) thread_yield();
            else thread_sleep(10);
        }
        if (pending.replied) {
            result = (int64_t)tsc_to_us(tsc_now() - start);
            *ttl = pending.ttl;
        }
    }
    pending.waiting = false;
    return result;
}

int64_t icmp_ping(struct net_addr to, uint64_t ms, uint8_t *ttl) {
    mutex_lock(&ping_lock);
    int64_t us = ping_once(to, ++ping_number, ms, ttl);
    mutex_unlock(&ping_lock);
    return us;
}
