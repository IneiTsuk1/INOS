#include "net.h"
#include "netdev.h"
#include "thread.h"
#include "timer.h"
#include "string.h"
#include "print.h"
#include "ip.h"
#include "ipv6.h"
#include "tcp.h"
#include "udp.h"
#include "loopback.h"
#include "neighbour.h"
#include "packet.h"
#include "vfs.h"

/* QEMU's "user" network: QEMU itself plays a router at 10.0.2.2, and
   hands out 10.0.2.15 to the first machine that asks. Since step 48 we
   ask, with DHCP; these are only used if nobody answers. */
struct net_config net = {
    .address = IP(10, 0, 2, 15),
    .netmask = IP(255, 255, 255, 0),
    .gateway = IP(10, 0, 2, 2),
};

const uint8_t broadcast_mac[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static struct thread *net_threads[NETDEV_MAX_QUEUES];     /* one for each receive queue */

/* ---- Ethernet ------------------------------------------------------------ */

bool ethernet_send(const uint8_t mac[6], uint16_t type, struct packet *p) {
    struct ethernet_header *h = packet_push(p, ETHERNET_HEADER);
    memcpy(h->destination, mac, 6);
    memcpy(h->source, net.mac, 6);
    h->type = htons(type);
    if (p->length < 60) {                       /* the shortest frame Ethernet allows */
        packet_finish_checksum(p);              /* the card would add up the padding too */
        size_t more = 60 - p->length;
        memset(packet_put(p, more), 0, more);
    }
    return netdev_send(p);
}

/* ---- ARP: which MAC address has this IP address? ------------------------- */

struct arp_packet {
    uint16_t hardware_type;         /* 1: Ethernet                    */
    uint16_t protocol_type;         /* 0x0800: IPv4                   */
    uint8_t hardware_size;          /* 6: bytes in a MAC address      */
    uint8_t protocol_size;          /* 4: bytes in an IPv4 address    */
    uint16_t operation;             /* 1: request, 2: reply           */
    uint8_t sender_mac[6];
    uint32_t sender_ip;
    uint8_t target_mac[6];
    uint32_t target_ip;
} __attribute__((packed));

#define ARP_REQUEST 1
#define ARP_REPLY   2

static void arp_send(uint16_t operation, const uint8_t to_mac[6], const uint8_t target_mac[6],
                     ip_addr target_ip) {
    struct packet *p = packet_alloc();
    if (p == NULL) return;
    struct arp_packet *a = packet_put(p, sizeof(*a));
    a->hardware_type = htons(1);
    a->protocol_type = htons(ETHERTYPE_IPV4);
    a->hardware_size = 6;
    a->protocol_size = 4;
    a->operation = htons(operation);
    memcpy(a->sender_mac, net.mac, 6);
    a->sender_ip = htonl(net.address);
    memcpy(a->target_mac, target_mac, 6);
    a->target_ip = htonl(target_ip);
    ethernet_send(to_mac, ETHERTYPE_ARP, p);
}

void arp_ask(ip_addr ip) {
    static const uint8_t unknown[6] = { 0 };
    arp_send(ARP_REQUEST, broadcast_mac, unknown, ip);
}

static void arp_receive(const struct packet *p) {
    if (p->length < sizeof(struct arp_packet)) return;
    const struct arp_packet *a = (const struct arp_packet *)p->data;
    if (ntohs(a->hardware_type) != 1 || ntohs(a->protocol_type) != ETHERTYPE_IPV4) return;
    ip_addr sender = ntohl(a->sender_ip), target = ntohl(a->target_ip);
    if (target != net.address || target == 0) return;           /* not about us */
    /* Whoever asked or answered, we now know their MAC address. (A sender
       of 0.0.0.0 only checks whether an address is free.) */
    if (sender != 0) neighbour_learned(addr_v4(sender), a->sender_mac, true);
    if (ntohs(a->operation) == ARP_REQUEST) {
        arp_send(ARP_REPLY, a->sender_mac, a->sender_mac, sender);
    }
}

/* ---- The net threads -------------------------------------------------------- */

/* One frame from the card: look at its type and pass it on. */
static void deliver(struct packet *p) {
    netdev_received(p);
    if (p->length < ETHERNET_HEADER) {
        packet_free(p);
        return;
    }
    uint16_t type = ntohs(((const struct ethernet_header *)p->data)->type);
    packet_pull(p, ETHERNET_HEADER);
    switch (type) {
    case ETHERTYPE_IPV4: ip_receive(p); break;              /* step 47 */
    case ETHERTYPE_IPV6: ipv6_receive(p); break;
    case ETHERTYPE_ARP: arp_receive(p); packet_free(p); break;
    default: packet_free(p); break;                         /* not a protocol we speak */
    }
}

/* Frames are handled here, not in the interrupt handler: replying takes
   locks. The interrupt masks itself and wakes us; we take frames until
   there are none, and only then allow it again. So a busy network costs one
   interrupt for many frames, not one each. */
static void net_main(void *arg) {
    int queue = (int)(uintptr_t)arg;
    for (;;) {
        while (netdev_receive(queue, deliver) > 0) { }
        if (netdev_receive_done(queue)) thread_block();     /* until net_wake */
    }
}

void net_wake(int queue) {
    struct thread *t = __atomic_load_n(&net_threads[queue], __ATOMIC_ACQUIRE);
    if (t != NULL) thread_unblock(t);
}

static struct thread *clock_thread;

void net_clock_wake(void) {
    struct thread *t = __atomic_load_n(&clock_thread, __ATOMIC_ACQUIRE);
    if (t != NULL) thread_unblock(t);
}

/* Everything in the network that happens because time passed. */
static void net_clock_main(void *arg) {
    (void)arg;
    uint64_t next = 0;
    for (;;) {
        if (timer_ticks() >= next) {
            next = timer_ticks() + 25;          /* four times a second */
            neighbour_tick();
            ipv6_tick();
        }
        /* TCP needs a finer clock, while it has connections. */
        bool busy = tcp_tick();
        thread_block_timeout(busy ? 10000000ull : 100000000ull);    /* or net_clock_wake */
    }
}

void net_init(void) {
    loopback_init();
    if (netdev_present()) {
        netdev_mac(net.mac);
        static const char *const names[NETDEV_MAX_QUEUES] = { "net", "net 2" };
        for (int q = 0; q < NETDEV_MAX_QUEUES && q < netdev_queues(); q++) {
            struct thread *t = thread_create_paused(names[q], net_main, (void *)(uintptr_t)q);
            if (t == NULL) continue;
            __atomic_store_n(&net_threads[q], t, __ATOMIC_RELEASE);
            thread_resume(t);
        }
        ipv6_init();
    } else {
        net.address = net.netmask = net.gateway = 0;    /* only ourselves */
    }
    struct thread *t = thread_create_paused("net clock", net_clock_main, NULL);
    if (t == NULL) return;
    __atomic_store_n(&clock_thread, t, __ATOMIC_RELEASE);
    thread_resume(t);
}

/* ---- Our address ------------------------------------------------------------ */

void net_set_address(const struct net_config *next) {
    ip_addr old = net.address;
    net.netmask = next->netmask;
    net.gateway = next->gateway;
    net.dns = next->dns;
    net.lease_seconds = next->lease_seconds;
    net.fixed = next->fixed;
    net.address = next->address;
    if (old != net.address && old != 0) tcp_address_gone(addr_v4(old));
}

/* The next word of `text` (cut to `size`), and where it ends. */
static const char *next_word(const char *text, char *out, size_t size) {
    size_t n = 0;
    while (*text == ' ' || *text == '\t') text++;
    for (; *text && *text != ' ' && *text != '\t' && *text != '\n' && *text != '\r'; text++) {
        if (n + 1 < size) out[n++] = *text;
    }
    out[n] = '\0';
    return text;
}

bool net_load_config(void) {
    struct vfs_node node;
    char text[256], word[32];
    if (!netdev_present() || !vfs_find("/etc/network", &node) || node.is_directory) return false;
    int64_t n = vfs_read(&node, 0, text, sizeof(text) - 1);
    if (n <= 0) return false;
    text[n] = '\0';
    const char *at = text;
    while (*at == '#' || *at == '\n') {         /* comments and empty lines */
        while (*at && *at != '\n') at++;
        if (*at) at++;
    }
    at = next_word(at, word, sizeof(word));
    if (strcmp(word, "dhcp") == 0) return true;
    struct net_config next = { .fixed = true };
    ip_addr *fields[] = { &next.address, &next.netmask, &next.gateway, &next.dns };
    bool ok = strcmp(word, "static") == 0;
    for (int i = 0; i < 4 && ok; i++) {
        at = next_word(at, word, sizeof(word));
        if (word[0] == '\0' && i >= 2) break;   /* no gateway, or no DNS */
        ok = ip_parse(word, fields[i]);
    }
    if (!ok || !net_config_ok(&next)) {
        kprintf("net: /etc/network makes no sense; using DHCP\n");
        return false;
    }
    net_set_address(&next);
    char a[16];
    kprintf("net: address %s, from /etc/network\n", ip_text(net.address, a));
    return true;
}

bool net_config_ok(const struct net_config *c) {
    ip_addr hosts = ~c->netmask;                /* must be ones at the end only */
    if (c->netmask == 0 || (hosts & (hosts + 1)) != 0) return false;
    if (c->address == 0 || c->address >> 24 == 127 || c->address >> 28 >= 14) return false;
    if (hosts > 1 && ((c->address & hosts) == 0 || (c->address & hosts) == hosts)) return false;
    return c->gateway == 0 || (c->gateway & c->netmask) == (c->address & c->netmask);
}

/* ---- IPv4 and IPv6 alike -------------------------------------------------------- */

struct net_addr net_source(struct net_addr to) {
    if (!addr_is_v4(to)) return ipv6_source(to);
    ip_addr from = ip_source(addr_v4_of(to));
    return from == 0 ? (struct net_addr){ 0 } : addr_v4(from);
}

bool net_send(struct net_addr from, struct net_addr to, uint8_t protocol, struct packet *p) {
    if (addr_is_v4(to)) return ip_send(addr_v4_of(from), addr_v4_of(to), protocol, p);
    return ipv6_send(from, to, protocol, 64, p);
}

uint32_t net_pseudo_sum(struct net_addr from, struct net_addr to, uint8_t protocol, size_t length) {
    uint32_t sum = protocol + (uint32_t)length;
    /* The first 12 bytes of an IPv4 address in here are not in its packets. */
    for (int i = addr_is_v4(to) ? 12 : 0; i < 16; i += 2) {
        sum += (uint32_t)(from.bytes[i] << 8 | from.bytes[i + 1]);
        sum += (uint32_t)(to.bytes[i] << 8 | to.bytes[i + 1]);
    }
    return sum;
}

void net_checksum(struct packet *p, size_t offset, uint32_t pseudo) {
    while (pseudo >> 16) pseudo = (pseudo & 0xFFFF) + (pseudo >> 16);
    uint16_t sum = htons((uint16_t)pseudo);
    memcpy(p->data + offset, &sum, 2);
    p->checksum_start = p->data;                /* netdev_send, or packet_finish_checksum */
    p->checksum_offset = (uint16_t)offset;
}

bool net_checksum_ok(const struct packet *p, uint32_t pseudo) {
    return p->checksum_ok || ip_checksum(p->data, p->length, pseudo) == 0;
}

uint32_t net_segment_size(struct net_addr to) {
    return addr_is_v4(to) ? 1460 : 1440;        /* 1500 - 20 or 40 (IP) - 20 (TCP) */
}

bool net_is_broadcast(struct net_addr a) {
    if (!addr_is_v4(a)) return false;
    ip_addr v4 = addr_v4_of(a), hosts = ~net.netmask;
    return v4 == 0xFFFFFFFF ||
           (hosts > 1 && net.address != 0 && (v4 & net.netmask) == (net.address & net.netmask) && (v4 & hosts) == hosts);
}

/* ---- Addresses as text ------------------------------------------------------ */

bool ip_parse(const char *text, ip_addr *out) {
    uint8_t bytes[4];
    if (!inet_parse_v4(text, bytes)) return false;
    *out = IP(bytes[0], bytes[1], bytes[2], bytes[3]);
    return true;
}

const char *ip_text(ip_addr a, char buffer[16]) {
    char *p = buffer;
    for (int part = 3; part >= 0; part--) {
        p = inet_put_decimal(p, (a >> (8 * part)) & 0xFF);
        *p++ = part ? '.' : '\0';
    }
    return buffer;
}

const char *mac_text(const uint8_t mac[6], char buffer[18]) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 6; i++) {
        buffer[3 * i] = hex[mac[i] >> 4];
        buffer[3 * i + 1] = hex[mac[i] & 15];
        buffer[3 * i + 2] = i < 5 ? ':' : '\0';
    }
    return buffer;
}

/* The UDP ports that something listens on. */
static void list_udp(void) {
    uint16_t ports[64];
    int count = udp_ports(ports, 64);
    for (int i = 0; i < count; i++) kprintf("udp *:%u *:* - 0 0\n", ports[i]);
}

void net_list_connections(bool details) {
    tcp_list(details);
    list_udp();
}
