#include "ip.h"
#include "e1000e.h"
#include "udp.h"
#include "tcp.h"
#include "thread.h"
#include "timer.h"
#include "string.h"
#include "print.h"
#include "lock.h"

/* ---- IPv4 ---------------------------------------------------------------------- */

uint16_t ip_checksum(const void *data, size_t length, uint32_t start) {
    const uint8_t *p = data;
    uint32_t sum = start;
    for (size_t i = 0; i + 1 < length; i += 2) sum += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (length & 1) sum += (uint32_t)p[length - 1] << 8;   /* pad the last byte */
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);   /* fold the carries back in */
    return htons((uint16_t)~sum);
}

static uint16_t next_id;

bool ip_send(ip_addr to, uint8_t protocol, uint8_t *frame, size_t length) {
    if (length > IP_PAYLOAD_MAX) return false;
    struct ipv4_header *h = (struct ipv4_header *)(frame + ETHERNET_HEADER);
    h->version_length = 0x45;
    h->tos = 0;
    h->total_length = htons(IP_HEADER + length);
    h->id = htons(__atomic_fetch_add(&next_id, 1, __ATOMIC_RELAXED));
    h->fragment = htons(0x4000);                /* "don't fragment" */
    h->ttl = 64;
    h->protocol = protocol;
    h->checksum = 0;
    h->source = htonl(net.address);
    h->destination = htonl(to);
    h->checksum = ip_checksum(h, IP_HEADER, 0);
    if (to == 0xFFFFFFFF) {                     /* everyone (DHCP, step 48) */
        return ethernet_send(broadcast_mac, ETHERTYPE_IPV4, frame, IP_HEADER + length);
    }
    /* On our network we can reach `to` directly; anything else goes to
       the gateway, which passes it on. */
    bool local = (to & net.netmask) == (net.address & net.netmask);
    return net_send_ipv4(local ? to : net.gateway, frame, IP_HEADER + length);
}

static void icmp_receive(ip_addr from, const struct ipv4_header *h, const uint8_t *data, size_t length);

void ip_receive(const uint8_t *data, size_t length) {
    if (length < IP_HEADER) return;
    const struct ipv4_header *h = (const struct ipv4_header *)data;
    size_t header = (h->version_length & 0x0F) * 4;
    size_t total = ntohs(h->total_length);
    if ((h->version_length >> 4) != 4 || header < IP_HEADER || total < header || total > length) return;
    if (ip_checksum(h, header, 0) != 0) return;     /* a correct header sums to 0 */
    /* Pieces of a fragmented packet: "more fragments" set, or an offset.
       We do not put them back together. */
    if (ntohs(h->fragment) & 0x3FFF) return;
    ip_addr from = ntohl(h->source), to = ntohl(h->destination);
    /* Not for us? While we have no address yet (DHCP, step 48), we take
       everything: the server's offer is for an address we don't have. */
    if (net.address != 0 && to != net.address && to != 0xFFFFFFFF) return;
    const uint8_t *payload = data + header;
    size_t payload_length = total - header;
    switch (h->protocol) {
    case IP_PROTOCOL_ICMP: icmp_receive(from, h, payload, payload_length); break;
    case IP_PROTOCOL_UDP:                                                         /* step 48 */
        /* A closed port: say so, unless it was a broadcast that nobody
           here wanted (then nobody expects an answer). */
        if (!udp_receive(from, to, payload, payload_length) && to != 0xFFFFFFFF) {
            icmp_unreachable(data, total, ICMP_PORT_UNREACHABLE);
        }
        break;
    case IP_PROTOCOL_TCP: tcp_receive(from, to, payload, payload_length); break;   /* step 49 */
    default: break;
    }
}

/* ---- ICMP: echo requests and replies (ping) ------------------------------------ */

struct icmp_echo {
    uint8_t type;                   /* 8: echo request, 0: echo reply */
    uint8_t code;
    uint16_t checksum;
    uint16_t id;
    uint16_t sequence;
} __attribute__((packed));

#define ICMP_ECHO_REPLY   0
#define ICMP_UNREACHABLE  3
#define ICMP_ECHO_REQUEST 8
#define PING_ID 0x4f53              /* "OS": tells our pings from anyone else's */
#define PING_DATA 32                /* bytes of payload, like Windows' ping */

static uint64_t answered;

/* The one ping we are waiting for. Each has a number of its own, so that a
   late answer to the one before is not taken for this one's. */
static struct mutex ping_lock;
static uint16_t ping_number;
static struct {
    volatile bool waiting, replied;
    uint16_t sequence;
    ip_addr to;
    uint8_t ttl;
} pending;

static void icmp_receive(ip_addr from, const struct ipv4_header *h, const uint8_t *data, size_t length) {
    if (length < sizeof(struct icmp_echo) || ip_checksum(data, length, 0) != 0) return;
    const struct icmp_echo *e = (const struct icmp_echo *)data;
    if (e->type == ICMP_ECHO_REQUEST && e->code == 0) {
        /* Send the same message back, with the type changed. */
        uint8_t frame[FRAME_MAX];
        uint8_t *reply = frame + IP_PAYLOAD_OFFSET;
        memcpy(reply, data, length);
        struct icmp_echo *r = (struct icmp_echo *)reply;
        r->type = ICMP_ECHO_REPLY;
        r->checksum = 0;
        r->checksum = ip_checksum(reply, length, 0);
        if (ip_send(from, IP_PROTOCOL_ICMP, frame, length)) answered++;
    } else if (e->type == ICMP_UNREACHABLE && length >= 8 + IP_HEADER + 4) {
        /* An error about a packet we sent: after 4 unused bytes comes that
           packet's IP header and its first 8 bytes. Say which port. */
        const struct ipv4_header *ours = (const struct ipv4_header *)(data + 8);
        const uint8_t *ports = data + 8 + (ours->version_length & 0x0F) * 4;
        if (ports + 4 <= data + length) {
            char a[16];
            kprintf("icmp: %s says %s port %u is unreachable (code %u)\n", ip_text(from, a),
                    ours->protocol == IP_PROTOCOL_UDP ? "UDP" : "a", (ports[2] << 8) | ports[3],
                    e->code);
        }
    } else if (e->type == ICMP_ECHO_REPLY && ntohs(e->id) == PING_ID) {
        if (pending.waiting && from == pending.to && ntohs(e->sequence) == pending.sequence) {
            pending.ttl = h->ttl;
            __atomic_store_n(&pending.replied, true, __ATOMIC_RELEASE);
        }
    }
}

void icmp_unreachable(const uint8_t *packet, size_t length, uint8_t code) {
    const struct ipv4_header *h = (const struct ipv4_header *)packet;
    size_t header = (h->version_length & 0x0F) * 4;
    size_t quoted = header + 8 < length ? header + 8 : length;    /* header + 8 bytes */
    uint8_t frame[FRAME_MAX];
    uint8_t *data = frame + IP_PAYLOAD_OFFSET;
    data[0] = ICMP_UNREACHABLE;
    data[1] = code;
    memset(data + 2, 0, 6);                     /* checksum, then 4 unused bytes */
    memcpy(data + 8, packet, quoted);
    uint16_t checksum = ip_checksum(data, 8 + quoted, 0);
    memcpy(data + 2, &checksum, 2);
    ip_send(ntohl(h->source), IP_PROTOCOL_ICMP, frame, 8 + quoted);
}

uint64_t icmp_answered(void) {
    return answered;
}

/* Time-stamp counter ticks per microsecond, measured once against the timer. */
static uint64_t tsc_per_us;

static uint64_t rdtsc(void) {
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

static int64_t ping_once(ip_addr to, uint16_t sequence, uint64_t ms, uint8_t *ttl) {
    if (tsc_per_us == 0) {
        uint64_t start = rdtsc();
        thread_sleep(100);
        tsc_per_us = (rdtsc() - start) / 100000;
        if (tsc_per_us == 0) tsc_per_us = 1;
    }
    uint8_t frame[FRAME_MAX];
    uint8_t *data = frame + IP_PAYLOAD_OFFSET;
    struct icmp_echo *e = (struct icmp_echo *)data;
    size_t length = sizeof(*e) + PING_DATA;
    e->type = ICMP_ECHO_REQUEST;
    e->code = 0;
    e->checksum = 0;
    e->id = htons(PING_ID);
    e->sequence = htons(sequence);
    for (int i = 0; i < PING_DATA; i++) data[sizeof(*e) + i] = 'a' + i % 26;
    e->checksum = ip_checksum(data, length, 0);

    pending.to = to;
    pending.sequence = sequence;
    pending.replied = false;
    pending.waiting = true;
    uint64_t start = rdtsc();
    int64_t result = -1;
    if (ip_send(to, IP_PROTOCOL_ICMP, frame, length)) {
        uint64_t give_up = timer_ticks() + ms / 10;
        /* Watch closely for the first 50 ms: a near reply comes far
           quicker than one 10 ms timer tick, and sleeping would add up to
           a tick to the time we measure. After that, sleep between looks. */
        while (!__atomic_load_n(&pending.replied, __ATOMIC_ACQUIRE) && timer_ticks() < give_up) {
            if (rdtsc() - start < 50000 * tsc_per_us) __builtin_ia32_pause();
            else thread_sleep(10);
        }
        if (pending.replied) {
            result = (int64_t)((rdtsc() - start) / tsc_per_us);
            *ttl = pending.ttl;
        }
    }
    pending.waiting = false;
    return result;
}

int64_t icmp_ping(ip_addr to, uint64_t ms, uint8_t *ttl) {
    mutex_lock(&ping_lock);
    int64_t us = ping_once(to, ++ping_number, ms, ttl);
    mutex_unlock(&ping_lock);
    return us;
}
