#include "dhcp.h"
#include "udp.h"
#include "e1000e.h"
#include "print.h"
#include "random.h"
#include "string.h"
#include "thread.h"
#include "timer.h"

/* A DHCP message is a BOOTP message (RFC 951) with options (RFC 2131,
   RFC 2132). The client talks from port 68 to the server's port 67. */
struct dhcp_message {
    uint8_t op;                     /* 1: request (from us), 2: reply   */
    uint8_t htype;                  /* 1: Ethernet                     */
    uint8_t hlen;                   /* 6: bytes in a MAC address       */
    uint8_t hops;
    uint32_t xid;                   /* our random number, to match replies */
    uint16_t secs;
    uint16_t flags;                 /* 0x8000: please broadcast the reply */
    uint32_t ciaddr;                /* our address, if we already have one */
    uint32_t yiaddr;                /* "your address": what the server offers */
    uint32_t siaddr;
    uint32_t giaddr;
    uint8_t chaddr[16];             /* our MAC, then zeros             */
    uint8_t sname[64];
    uint8_t file[128];
    uint32_t magic;                 /* 99.130.83.99: options follow    */
    uint8_t options[];
} __attribute__((packed));

#define DHCP_MAGIC 0x63825363
#define CLIENT_PORT 68
#define SERVER_PORT 67

/* Option codes. Each option is: code, length, that many bytes. */
#define OPTION_PAD          0
#define OPTION_NETMASK      1
#define OPTION_ROUTER       3
#define OPTION_DNS          6
#define OPTION_REQUESTED_IP 50
#define OPTION_LEASE_TIME   51
#define OPTION_MESSAGE_TYPE 53
#define OPTION_SERVER_ID    54
#define OPTION_PARAMETERS   55
#define OPTION_END          255

/* Values of OPTION_MESSAGE_TYPE. */
#define DHCPDISCOVER 1
#define DHCPOFFER    2
#define DHCPREQUEST  3
#define DHCPACK      5
#define DHCPNAK      6

/* What the reply we are waiting for said. The net thread fills it in
   (in got_reply) and the waiting thread reads it. */
static struct {
    uint32_t xid;
    uint8_t wanted;                 /* DHCPOFFER, then DHCPACK */
    volatile bool arrived;
    uint8_t type;
    ip_addr offered, server, netmask, router, dns;
    uint32_t lease;
} reply;

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void got_reply(void *context, ip_addr from, uint16_t from_port,
                      const uint8_t *data, size_t length) {
    (void)context;
    (void)from;
    const struct dhcp_message *m = (const struct dhcp_message *)data;
    if (from_port != SERVER_PORT || length < sizeof(*m) || m->op != 2 ||
        ntohl(m->magic) != DHCP_MAGIC || m->xid != reply.xid || reply.arrived) {
        return;                     /* not an answer to our question */
    }
    uint8_t type = 0;
    ip_addr server = 0, netmask = 0, router = 0, dns = 0;
    uint32_t lease = 0;
    /* Walk the options. */
    const uint8_t *p = m->options, *end = data + length;
    while (p < end && *p != OPTION_END) {
        if (*p == OPTION_PAD) { p++; continue; }
        if (p + 2 > end || p + 2 + p[1] > end) break;   /* cut short */
        uint8_t code = p[0], size = p[1];
        const uint8_t *value = p + 2;
        if (code == OPTION_MESSAGE_TYPE && size >= 1) type = value[0];
        if (code == OPTION_SERVER_ID && size >= 4) server = get32(value);
        if (code == OPTION_NETMASK && size >= 4) netmask = get32(value);
        if (code == OPTION_ROUTER && size >= 4) router = get32(value);    /* the first one */
        if (code == OPTION_DNS && size >= 4) dns = get32(value);
        if (code == OPTION_LEASE_TIME && size >= 4) lease = get32(value);
        p += 2 + size;
    }
    if (type != reply.wanted && type != DHCPNAK) return;
    reply.type = type;
    reply.offered = ntohl(m->yiaddr);
    reply.server = server;
    reply.netmask = netmask;
    reply.router = router;
    reply.dns = dns;
    reply.lease = lease;
    __atomic_store_n(&reply.arrived, true, __ATOMIC_RELEASE);
}

/* Build and broadcast one message. For a DHCPREQUEST, `requested` and
   `server` say which offer we take. */
static bool send_message(uint8_t type, ip_addr requested, ip_addr server) {
    uint8_t frame[FRAME_MAX];
    memset(frame, 0, sizeof(frame));
    struct dhcp_message *m = (struct dhcp_message *)(frame + UDP_PAYLOAD_OFFSET);
    m->op = 1;
    m->htype = 1;
    m->hlen = 6;
    m->xid = reply.xid;
    m->flags = htons(0x8000);       /* we have no address yet: broadcast to us */
    memcpy(m->chaddr, net.mac, 6);
    m->magic = htonl(DHCP_MAGIC);
    uint8_t *o = m->options;
    *o++ = OPTION_MESSAGE_TYPE; *o++ = 1; *o++ = type;
    if (type == DHCPREQUEST) {
        *o++ = OPTION_REQUESTED_IP; *o++ = 4;
        for (int shift = 24; shift >= 0; shift -= 8) *o++ = (uint8_t)(requested >> shift);
        *o++ = OPTION_SERVER_ID; *o++ = 4;
        for (int shift = 24; shift >= 0; shift -= 8) *o++ = (uint8_t)(server >> shift);
    }
    *o++ = OPTION_PARAMETERS; *o++ = 4;          /* what we want to be told */
    *o++ = OPTION_NETMASK; *o++ = OPTION_ROUTER; *o++ = OPTION_DNS; *o++ = OPTION_LEASE_TIME;
    *o++ = OPTION_END;
    size_t length = (size_t)(o - (uint8_t *)m);
    if (length < 300) length = 300;              /* BOOTP's minimum size; old servers want it */
    /* From 0.0.0.0 to everyone: we have no address, and don't know the server's. */
    return udp_send(0xFFFFFFFF, CLIENT_PORT, SERVER_PORT, frame, length);
}

/* Send `type` and wait up to `ms` for the reply we want. Tries 3 times. */
static bool ask(uint8_t type, uint8_t wanted, ip_addr requested, ip_addr server, uint64_t ms) {
    for (int attempt = 0; attempt < 3; attempt++) {
        reply.wanted = wanted;
        __atomic_store_n(&reply.arrived, false, __ATOMIC_RELEASE);
        if (!send_message(type, requested, server)) return false;
        uint64_t give_up = timer_ticks() + ms / 10;
        while (timer_ticks() < give_up) {
            if (__atomic_load_n(&reply.arrived, __ATOMIC_ACQUIRE)) return true;
            thread_sleep(10);
        }
    }
    return false;
}

bool dhcp_configure(void) {
    if (!udp_bind(CLIENT_PORT, got_reply, NULL)) return false;
    struct net_config old = net;
    net.address = 0;                /* send from 0.0.0.0, and take any reply */
    reply.xid = (uint32_t)random_u64();
    bool ok = false;
    char a[16], b[16], c[16], d[16];
    /* 1. DISCOVER: "is there a DHCP server?"  2. OFFER: "you can have this". */
    if (!ask(DHCPDISCOVER, DHCPOFFER, 0, 0, 1000)) {
        kprintf("dhcp: no server answered\n");
    } else {
        ip_addr offered = reply.offered, server = reply.server;
        kprintf("dhcp: %s offers %s\n", ip_text(server, a), ip_text(offered, b));
        /* 3. REQUEST: "I'll take it".  4. ACK: "it's yours" (or NAK: "no"). */
        if (!ask(DHCPREQUEST, DHCPACK, offered, server, 1000)) {
            kprintf("dhcp: no answer to our request\n");
        } else if (reply.type == DHCPNAK) {
            kprintf("dhcp: %s said no\n", ip_text(server, a));
        } else {
            net.address = reply.offered;
            net.netmask = reply.netmask ? reply.netmask : IP(255, 255, 255, 0);
            net.gateway = reply.router;
            net.dns = reply.dns;
            net.lease_seconds = reply.lease;
            kprintf("dhcp: address %s, netmask %s, gateway %s, DNS %s, lease %u s\n",
                    ip_text(net.address, a), ip_text(net.netmask, b), ip_text(net.gateway, c),
                    ip_text(net.dns, d), net.lease_seconds);
            ok = true;
        }
    }
    if (!ok) net = old;             /* keep the settings we had */
    udp_unbind(CLIENT_PORT);
    return ok;
}
