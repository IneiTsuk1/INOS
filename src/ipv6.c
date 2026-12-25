#include "ipv6.h"
#include "e1000e.h"
#include "ip.h"
#include "lock.h"
#include "loopback.h"
#include "neighbour.h"
#include "print.h"
#include "string.h"
#include "tcp.h"
#include "timer.h"
#include "udp.h"

struct ipv6_header {
    uint32_t version;               /* 6 in the top 4 bits, then traffic class and flow */
    uint16_t length;                /* of what comes after this header */
    uint8_t next;                   /* the protocol, or an extension header */
    uint8_t hop_limit;              /* like IPv4's ttl */
    uint8_t source[16], destination[16];
} __attribute__((packed));
_Static_assert(sizeof(struct ipv6_header) == IPV6_HEADER, "an IPv6 header is 40 bytes");

/* Extension headers, between the IPv6 header and what it carries. */
#define NEXT_HOP_BY_HOP  0
#define NEXT_ROUTING     43
#define NEXT_DESTINATION 60

#define ICMPV6_UNREACHABLE 1
#define ICMPV6_TOO_BIG     2
#define ICMPV6_MLD_QUERY   130      /* "who listens to which multicast address?" */
#define ICMPV6_MLD_REPORT  131
#define ICMPV6_ROUTER_SOLICITATION    133
#define ICMPV6_ROUTER_ADVERTISEMENT   134
#define ICMPV6_NEIGHBOUR_SOLICITATION 135
#define ICMPV6_NEIGHBOUR_ADVERTISEMENT 136
#define PORT_UNREACHABLE   4        /* a code of "unreachable" */

/* Options in neighbour discovery messages: type, length in 8 bytes, value. */
#define OPTION_SOURCE_MAC 1
#define OPTION_TARGET_MAC 2
#define OPTION_PREFIX     3
#define OPTION_DNS        25        /* RFC 8106 */

#define FOREVER 0xFFFFFFFFu
#define CHECK_TICKS 100             /* a second for someone to say "that is mine" */

/* An address of ours. It may not be used until nobody has objected to it
   for a second (duplicate address detection). */
struct own_address {
    enum { NONE, CHECKING, USABLE, TAKEN } state;
    struct net_addr address;
    uint64_t since;                 /* timer tick */
};

static struct lock ipv6_lock;       /* guards the settings below; never held while sending */
LOCK_STATS(ipv6, &ipv6_lock, "ipv6");
static struct own_address link_local, global;
static bool prefix_on_link;
static uint64_t global_ends, gateway_ends, dns_ends;     /* timer ticks; 0: for ever */
static struct net_addr gateway, dns_server;
static int solicitations;           /* router solicitations left to send */
static uint64_t solicit_at;

static const struct net_addr all_nodes = { .bytes = { 0xFF, 0x02, [15] = 1 } };
static const struct net_addr all_routers = { .bytes = { 0xFF, 0x02, [15] = 2 } };
static const struct net_addr nobody;    /* "::" */

static bool is_multicast(struct net_addr a) { return a.bytes[0] == 0xFF; }
static bool is_link_local(struct net_addr a) { return a.bytes[0] == 0xFE && (a.bytes[1] & 0xC0) == 0x80; }
static bool is_loopback(struct net_addr a) {
    static const struct net_addr one = { .bytes = { [15] = 1 } };
    return addr_equal(a, one);
}

/* Where questions about `a` go: only machines whose address ends in the
   same 3 bytes listen there, instead of everyone as for ARP. */
static struct net_addr solicited_node(struct net_addr a) {
    struct net_addr out = { .bytes = { 0xFF, 0x02, [11] = 1, [12] = 0xFF } };
    memcpy(out.bytes + 13, a.bytes + 13, 3);
    return out;
}

static void multicast_mac(struct net_addr a, uint8_t mac[6]) {
    mac[0] = mac[1] = 0x33;
    memcpy(mac + 2, a.bytes + 12, 4);
}

static bool same_prefix(struct net_addr a, struct net_addr b) { return a.halves[0] == b.halves[0]; }

static bool is_usable(const struct own_address *own, struct net_addr a) {
    return own->state == USABLE && addr_equal(own->address, a);
}

/* ---- Sending ---------------------------------------------------------------------- */

struct net_addr ipv6_source(struct net_addr to) {
    if (is_loopback(to)) return to;
    struct net_addr from = nobody;
    lock_acquire(&ipv6_lock);
    if (is_usable(&link_local, to) || is_usable(&global, to)) from = to;    /* ourselves */
    else if (global.state == USABLE && !is_link_local(to) && !(is_multicast(to) && to.bytes[1] == 2)) from = global.address;
    else if (link_local.state == USABLE) from = link_local.address;
    lock_release(&ipv6_lock);
    return from;
}

bool ipv6_send(struct net_addr from, struct net_addr to, uint8_t protocol, uint8_t hop_limit,
               struct packet *p) {
    if (p->length > IPV6_PAYLOAD_MAX) {
        packet_free(p);
        return false;
    }
    uint16_t length = (uint16_t)p->length;
    struct ipv6_header *h = packet_push(p, IPV6_HEADER);
    h->version = htonl(6u << 28);
    h->length = htons(length);
    h->next = protocol;
    h->hop_limit = hop_limit;
    memcpy(h->source, from.bytes, 16);
    memcpy(h->destination, to.bytes, 16);
    if (is_multicast(to)) {
        uint8_t mac[6];
        multicast_mac(to, mac);
        return ethernet_send(mac, ETHERTYPE_IPV6, p);
    }
    lock_acquire(&ipv6_lock);
    bool ours = is_loopback(to) || is_usable(&link_local, to) || is_usable(&global, to);
    bool near = is_link_local(to) || (global.state == USABLE && prefix_on_link && same_prefix(to, global.address));
    struct net_addr hop = near ? to : gateway;
    lock_release(&ipv6_lock);
    if (ours) return loopback_send(p, ETHERTYPE_IPV6);
    if (addr_is_zero(hop) || is_loopback(from)) {
        packet_free(p);
        return false;
    }
    return neighbour_send(hop, ETHERTYPE_IPV6, p);
}

/* An ICMPv6 message of `length` bytes, zeroed but for its type. */
static struct packet *icmp_new(uint8_t type, uint8_t code, size_t length) {
    struct packet *p = packet_alloc();
    if (p == NULL) return NULL;
    uint8_t *m = packet_put(p, length);
    memset(m, 0, length);
    m[0] = type;
    m[1] = code;
    return p;
}

static void icmp_send(struct net_addr from, struct net_addr to, uint8_t hop_limit, struct packet *p) {
    uint16_t sum = ip_checksum(p->data, p->length, net_pseudo_sum(from, to, IP_PROTOCOL_ICMPV6, p->length));
    memcpy(p->data + 2, &sum, 2);
    ipv6_send(from, to, IP_PROTOCOL_ICMPV6, hop_limit, p);
}

/* "Who has `target`?" From "::" to check an address of our own. */
static void send_solicitation(struct net_addr from, struct net_addr target) {
    bool checking = addr_is_zero(from);
    struct packet *p = icmp_new(ICMPV6_NEIGHBOUR_SOLICITATION, 0, checking ? 24 : 32);
    if (p == NULL) return;
    memcpy(p->data + 8, target.bytes, 16);
    if (!checking) {
        p->data[24] = OPTION_SOURCE_MAC;
        p->data[25] = 1;
        memcpy(p->data + 26, net.mac, 6);
    }
    icmp_send(from, solicited_node(target), 255, p);
}

void ipv6_ask(struct net_addr address) {
    struct net_addr from = ipv6_source(address);
    if (!addr_is_zero(from)) send_solicitation(from, address);
}

/* "I have `target`." */
static void send_advertisement(struct net_addr target, struct net_addr to) {
    bool everyone = addr_is_zero(to);           /* asked by someone without an address */
    struct packet *p = icmp_new(ICMPV6_NEIGHBOUR_ADVERTISEMENT, 0, 32);
    if (p == NULL) return;
    p->data[4] = everyone ? 0x20 : 0x60;        /* "forget what you knew"; and "you asked" */
    memcpy(p->data + 8, target.bytes, 16);
    p->data[24] = OPTION_TARGET_MAC;
    p->data[25] = 1;
    memcpy(p->data + 26, net.mac, 6);
    icmp_send(target, everyone ? all_nodes : to, 255, p);
}

/* Tell switches and routers that we listen to a multicast address
   (RFC 2710): a switch may otherwise not pass its frames on to us. */
static void send_report(struct net_addr group, struct net_addr from) {
    struct packet *p = icmp_new(ICMPV6_MLD_REPORT, 0, 24);
    if (p == NULL) return;
    memcpy(p->data + 8, group.bytes, 16);
    uint16_t sum = ip_checksum(p->data, p->length, net_pseudo_sum(from, group, IP_PROTOCOL_ICMPV6, p->length));
    memcpy(p->data + 2, &sum, 2);
    /* Routers look at it only with this option, "router alert". */
    static const uint8_t alert[8] = { IP_PROTOCOL_ICMPV6, 0, 5, 2, 0, 0, 1, 0 };
    memcpy(packet_push(p, sizeof(alert)), alert, sizeof(alert));
    ipv6_send(from, group, NEXT_HOP_BY_HOP, 1, p);
}

static void report_all(void) {
    struct own_address own[2];
    lock_acquire(&ipv6_lock);
    own[0] = link_local;
    own[1] = global;
    lock_release(&ipv6_lock);
    for (int i = 0; i < 2; i++) {
        if (own[i].state == NONE || own[i].state == TAKEN) continue;
        send_report(solicited_node(own[i].address), own[0].state == USABLE ? own[0].address : nobody);
    }
}

/* ---- Our addresses ------------------------------------------------------------------- */

/* The low half of our addresses, from the MAC address (RFC 4291, appendix A). */
static void put_interface_id(struct net_addr *a) {
    const uint8_t id[8] = { net.mac[0] ^ 2, net.mac[1], net.mac[2], 0xFF, 0xFE, net.mac[3], net.mac[4], net.mac[5] };
    memcpy(a->bytes + 8, id, 8);
}

/* Begin to use `address`: first ask whether someone else does. */
static void begin_check(struct own_address *own, struct net_addr address) {
    uint8_t mac[6];
    lock_acquire(&ipv6_lock);
    own->address = address;
    own->state = CHECKING;
    own->since = timer_ticks();
    lock_release(&ipv6_lock);
    multicast_mac(solicited_node(address), mac);
    e1000e_accept_multicast(mac);
    report_all();
    send_solicitation(nobody, address);
}

/* Someone else has the address that we are checking. */
static void address_taken(struct net_addr address) {
    char text[INET_TEXT];
    bool ours = false;
    lock_acquire(&ipv6_lock);
    struct own_address *all[] = { &link_local, &global };
    for (int i = 0; i < 2; i++) {
        if (all[i]->state == CHECKING && addr_equal(all[i]->address, address)) {
            all[i]->state = TAKEN;
            ours = true;
        }
    }
    lock_release(&ipv6_lock);
    if (ours) kprintf("ipv6: another machine has %s: not using it\n", addr_text(address, text));
}

void ipv6_solicit(void) {
    lock_acquire(&ipv6_lock);
    solicitations = 3;
    solicit_at = 0;
    lock_release(&ipv6_lock);
}

void ipv6_init(void) {
    uint8_t mac[6];
    struct net_addr address = { .bytes = { 0xFE, 0x80 } };
    put_interface_id(&address);
    multicast_mac(all_nodes, mac);
    e1000e_accept_multicast(mac);
    begin_check(&link_local, address);
    ipv6_solicit();
}

static uint64_t ends_after(uint32_t seconds) {
    return seconds == FOREVER ? 0 : timer_ticks() + (uint64_t)seconds * 100;
}

void ipv6_tick(void) {
    char text[INET_TEXT];
    struct net_addr ready = nobody, gone = nobody;
    bool solicit = false;
    if (link_local.state == NONE) return;       /* no card */
    uint64_t now = timer_ticks();
    lock_acquire(&ipv6_lock);
    struct own_address *all[] = { &link_local, &global };
    for (int i = 0; i < 2; i++) {
        if (all[i]->state == CHECKING && now - all[i]->since >= CHECK_TICKS) {
            all[i]->state = USABLE;
            ready = all[i]->address;
        }
    }
    if (global.state != NONE && global_ends != 0 && now >= global_ends) {
        gone = global.address;
        global.state = NONE;
    }
    if (gateway_ends != 0 && now >= gateway_ends) gateway = nobody;
    if (dns_ends != 0 && now >= dns_ends) dns_server = nobody;
    if (link_local.state == USABLE && solicitations > 0 && now >= solicit_at) {
        solicitations--;
        solicit_at = now + 400;
        solicit = true;
    }
    struct net_addr from = link_local.address;
    lock_release(&ipv6_lock);
    if (!addr_is_zero(ready)) kprintf("ipv6: address %s\n", addr_text(ready, text));
    if (!addr_is_zero(gone)) {
        kprintf("ipv6: the time of %s is up\n", addr_text(gone, text));
        tcp_address_gone(gone);
    }
    if (solicit) {
        struct packet *p = icmp_new(ICMPV6_ROUTER_SOLICITATION, 0, 16);
        if (p == NULL) return;
        p->data[8] = OPTION_SOURCE_MAC;
        p->data[9] = 1;
        memcpy(p->data + 10, net.mac, 6);
        icmp_send(from, all_routers, 255, p);
    }
}

void ipv6_get_config(struct ipv6_config *out) {
    memset(out, 0, sizeof(*out));
    lock_acquire(&ipv6_lock);
    if (link_local.state == USABLE) out->link_local = link_local.address;
    if (global.state == USABLE) {
        out->address = global.address;
        out->prefix_length = 64;
        out->on_link = prefix_on_link;
    }
    out->gateway = gateway;
    out->dns = dns_server;
    lock_release(&ipv6_lock);
}

/* ---- Neighbour discovery: what others say ------------------------------------------------ */

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static struct net_addr get_address(const uint8_t *p) {
    struct net_addr a;
    memcpy(a.bytes, p, 16);
    return a;
}

/* The next option at *at, and its size; NULL at the end or if it is damaged. */
static const uint8_t *next_option(const uint8_t **at, const uint8_t *end, size_t *size) {
    const uint8_t *option = *at;
    if (end - option < 8 || option[1] == 0 || (size_t)(end - option) < option[1] * 8u) return NULL;
    *size = option[1] * 8u;
    *at = option + *size;
    return option;
}

/* A router tells which prefix the machines on this network have, whether it
   passes packets on, and who turns names into addresses. */
static void router_advertisement(struct net_addr from, const uint8_t *m, size_t length) {
    if (length < 16 || !is_link_local(from)) return;
    uint32_t router_seconds = (uint32_t)(m[6] << 8 | m[7]);
    struct net_addr fresh = nobody;
    const uint8_t *at = m + 16, *end = m + length, *o;
    size_t size;
    lock_acquire(&ipv6_lock);
    if (router_seconds != 0) {
        gateway = from;
        gateway_ends = ends_after(router_seconds);
    } else if (addr_equal(gateway, from)) {
        gateway = nobody;                       /* it does not pass packets on any more */
    }
    solicitations = 0;
    while ((o = next_option(&at, end, &size)) != NULL) {
        if (o[0] == OPTION_PREFIX && size >= 32 && o[2] == 64) {
            struct net_addr prefix = get_address(o + 16);
            uint32_t valid = get32(o + 4), preferred = get32(o + 8);
            bool make_address = o[3] & 0x40;
            if (!make_address || is_link_local(prefix) || is_multicast(prefix) || preferred > valid) continue;
            if (global.state != NONE && same_prefix(global.address, prefix)) {
                /* Someone who forges a short time must not take our address
                   away at once: never less than two hours (RFC 4862, 5.5.3). */
                uint64_t ends = ends_after(valid), least = timer_ticks() + 7200 * 100;
                if (ends == 0 || ends > least || (global_ends != 0 && ends > global_ends)) global_ends = ends;
                else if (global_ends == 0 || global_ends > least) global_ends = least;
                prefix_on_link = o[3] & 0x80;
            } else if (global.state == NONE && valid > 0) {
                fresh = prefix;                 /* only one: the first we hear of */
                put_interface_id(&fresh);
                global_ends = ends_after(valid);
                prefix_on_link = o[3] & 0x80;
            }
        } else if (o[0] == OPTION_DNS && size >= 24) {
            uint32_t seconds = get32(o + 4);
            dns_server = seconds ? get_address(o + 8) : nobody;
            dns_ends = ends_after(seconds);
        }
    }
    lock_release(&ipv6_lock);
    at = m + 16;
    while ((o = next_option(&at, end, &size)) != NULL) {
        if (o[0] == OPTION_SOURCE_MAC) neighbour_learned(from, o + 2, true);
    }
    if (!addr_is_zero(fresh)) begin_check(&global, fresh);
}

static void neighbour_solicitation(struct net_addr from, const uint8_t *m, size_t length) {
    if (length < 24) return;
    struct net_addr target = get_address(m + 8);
    lock_acquire(&ipv6_lock);
    bool ours = is_usable(&link_local, target) || is_usable(&global, target);
    lock_release(&ipv6_lock);
    if (addr_is_zero(from)) address_taken(target);      /* they want what we are checking too */
    if (!ours) return;
    const uint8_t *at = m + 24, *end = m + length, *o;
    size_t size;
    while (!addr_is_zero(from) && (o = next_option(&at, end, &size)) != NULL) {
        if (o[0] == OPTION_SOURCE_MAC) neighbour_learned(from, o + 2, true);
    }
    send_advertisement(target, from);
}

static void neighbour_advertisement(const uint8_t *m, size_t length) {
    if (length < 24) return;
    struct net_addr target = get_address(m + 8);
    address_taken(target);
    const uint8_t *at = m + 24, *end = m + length, *o;
    size_t size;
    while ((o = next_option(&at, end, &size)) != NULL) {
        if (o[0] == OPTION_TARGET_MAC) neighbour_learned(target, o + 2, false);
    }
}

/* ---- Receiving --------------------------------------------------------------------------- */

static void icmp_receive(struct net_addr from, struct net_addr to, uint8_t hop_limit, const uint8_t *m,
                         size_t length) {
    if (length < 8 || ip_checksum(m, length, net_pseudo_sum(from, to, IP_PROTOCOL_ICMPV6, length)) != 0) return;
    /* Neighbour discovery only believes this network's own machines: a packet
       that came through a router has a hop limit below 255. */
    if (m[0] >= ICMPV6_ROUTER_SOLICITATION && m[0] <= 137 && (hop_limit != 255 || m[1] != 0)) return;
    switch (m[0]) {
    case ICMPV6_ECHO_REQUEST: {
        struct net_addr reply_from = is_multicast(to) ? ipv6_source(from) : to;
        struct packet *p = addr_is_zero(reply_from) || is_multicast(from) ? NULL : icmp_new(ICMPV6_ECHO_REPLY, 0, length);
        if (p == NULL) break;
        memcpy(p->data + 4, m + 4, length - 4);
        icmp_send(reply_from, from, 64, p);
        icmp_count_answer();
        break;
    }
    case ICMPV6_ECHO_REPLY:
        icmp_ping_reply(from, (const struct icmp_echo *)m, hop_limit);
        break;
    case ICMPV6_UNREACHABLE:
    case ICMPV6_TOO_BIG: {
        if (length < 8 + IPV6_HEADER + 4) break;
        const struct ipv6_header *ours = (const struct ipv6_header *)(m + 8);
        /* Our packets have no extension headers where there are ports. A
           path that takes less than 1280 bytes does not exist (RFC 8201). */
        uint32_t mtu = m[0] == ICMPV6_TOO_BIG ? get32(m + 4) : 0;
        if (m[0] == ICMPV6_TOO_BIG && mtu < 1280) mtu = 1280;
        if (ours->next != IP_PROTOCOL_TCP && ours->next != IP_PROTOCOL_UDP) break;
        icmp_problem(from, get_address(ours->source), get_address(ours->destination), ours->next,
                     m + 8 + IPV6_HEADER, m[1], mtu);
        break;
    }
    case ICMPV6_MLD_QUERY: report_all(); break;
    case ICMPV6_ROUTER_ADVERTISEMENT: router_advertisement(from, m, length); break;
    case ICMPV6_NEIGHBOUR_SOLICITATION: neighbour_solicitation(from, m, length); break;
    case ICMPV6_NEIGHBOUR_ADVERTISEMENT: neighbour_advertisement(m, length); break;
    default: break;
    }
}

/* Is a packet to `to` for us? */
static bool for_us(struct net_addr to, bool loopback) {
    if (is_loopback(to)) return loopback;
    if (addr_equal(to, all_nodes)) return true;
    bool ours = false;
    lock_acquire(&ipv6_lock);
    struct own_address *all[] = { &link_local, &global };
    for (int i = 0; i < 2; i++) {
        if (all[i]->state == NONE || all[i]->state == TAKEN) continue;
        if (all[i]->state == USABLE && addr_equal(to, all[i]->address)) ours = true;
        if (addr_equal(to, solicited_node(all[i]->address))) ours = true;
    }
    lock_release(&ipv6_lock);
    return ours;
}

/* Tell the sender of `p` that nobody has its port. `p` is whole again. */
static void send_unreachable(struct net_addr from, struct net_addr to, const struct packet *packet) {
    size_t quoted = packet->length < 1232 ? packet->length : 1232;     /* so that 1280 bytes hold it */
    struct packet *p = icmp_new(ICMPV6_UNREACHABLE, PORT_UNREACHABLE, 8 + quoted);
    if (p == NULL) return;
    memcpy(p->data + 8, packet->data, quoted);
    icmp_send(to, from, 64, p);
}

void ipv6_receive(struct packet *p) {
    const struct ipv6_header *h = (const struct ipv6_header *)p->data;
    if (p->length < IPV6_HEADER || ntohl(h->version) >> 28 != 6 || ntohs(h->length) > p->length - IPV6_HEADER) {
        packet_free(p);
        return;
    }
    struct net_addr from = get_address(h->source), to = get_address(h->destination);
    uint8_t next = h->next, hop_limit = h->hop_limit;
    /* An IPv4 address in here would be taken for a packet that came over
       IPv4: only a forger sends one. */
    if (!for_us(to, p->loopback) || is_multicast(from) || addr_is_v4(from) || (is_loopback(from) && !p->loopback)) {
        packet_free(p);
        return;
    }
    p->length = IPV6_HEADER + ntohs(h->length);
    size_t headers = IPV6_HEADER;
    packet_pull(p, IPV6_HEADER);
    /* Step over extension headers that ask nothing of us. A fragment, or
       anything else, is dropped below. */
    while (next == NEXT_HOP_BY_HOP || next == NEXT_DESTINATION || next == NEXT_ROUTING) {
        size_t size = p->length >= 8 ? p->data[1] * 8u + 8 : 0;
        if (size == 0 || size > p->length || (next == NEXT_ROUTING && p->data[3] != 0)) {
            packet_free(p);
            return;
        }
        next = p->data[0];
        packet_pull(p, size);
        headers += size;
    }
    switch (next) {
    case IP_PROTOCOL_ICMPV6: icmp_receive(from, to, hop_limit, p->data, p->length); break;
    case IP_PROTOCOL_TCP:
        if (!is_multicast(to)) tcp_receive(from, to, p);
        break;
    case IP_PROTOCOL_UDP: {
        enum udp_result result = udp_receive(from, to, p);
        if (result == UDP_KEPT) return;
        if (result == UDP_NOBODY && !is_multicast(to) && !addr_is_zero(from)) {
            packet_push(p, headers);
            send_unreachable(from, to, p);
        }
        break;
    }
    default: break;
    }
    packet_free(p);
}
