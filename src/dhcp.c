#include "dhcp.h"
#include "udp.h"
#include "dns.h"
#include "e1000e.h"
#include "mutex.h"
#include "packet.h"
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
#define FOREVER 0xFFFFFFFFu          /* a lease that does not end */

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

static bool got_reply(void *context, struct net_addr from, uint16_t from_port, struct packet *p) {
    (void)context;
    (void)from;
    const uint8_t *data = p->data;
    size_t length = p->length;
    const struct dhcp_message *m = (const struct dhcp_message *)data;
    if (from_port != SERVER_PORT || length < sizeof(*m) || m->op != 2 ||
        ntohl(m->magic) != DHCP_MAGIC || m->xid != reply.xid || reply.arrived) {
        return false;               /* not an answer to our question */
    }
    uint8_t type = 0;
    ip_addr server = 0, netmask = 0, router = 0, dns = 0;
    uint32_t lease = 0;
    /* Walk the options. */
    const uint8_t *o = m->options, *end = data + length;
    while (o < end && *o != OPTION_END) {
        if (*o == OPTION_PAD) { o++; continue; }
        if (o + 2 > end || o + 2 + o[1] > end) break;   /* cut short */
        uint8_t code = o[0], size = o[1];
        const uint8_t *value = o + 2;
        if (code == OPTION_MESSAGE_TYPE && size >= 1) type = value[0];
        if (code == OPTION_SERVER_ID && size >= 4) server = get32(value);
        if (code == OPTION_NETMASK && size >= 4) netmask = get32(value);
        if (code == OPTION_ROUTER && size >= 4) router = get32(value);    /* the first one */
        if (code == OPTION_DNS && size >= 4) dns = get32(value);
        if (code == OPTION_LEASE_TIME && size >= 4) lease = get32(value);
        o += 2 + size;
    }
    if (type != reply.wanted && type != DHCPNAK) return false;
    reply.type = type;
    reply.offered = ntohl(m->yiaddr);
    reply.server = server;
    reply.netmask = netmask;
    reply.router = router;
    reply.dns = dns;
    reply.lease = lease;
    __atomic_store_n(&reply.arrived, true, __ATOMIC_RELEASE);
    return false;
}

/* Build and broadcast one message. For a DHCPREQUEST, `requested` and
   `server` say which offer we take; to renew (`keep` is our address), they
   are left out, and it goes to `to` alone. */
static bool send_message(uint8_t type, ip_addr requested, ip_addr server, ip_addr keep, ip_addr to) {
    uint8_t message[600] __attribute__((aligned(4)));
    memset(message, 0, sizeof(message));
    struct dhcp_message *m = (struct dhcp_message *)message;
    m->op = 1;
    m->htype = 1;
    m->hlen = 6;
    m->xid = reply.xid;
    if (keep != 0) m->ciaddr = htonl(keep);
    else m->flags = htons(0x8000);  /* we have no address yet: broadcast to us */
    memcpy(m->chaddr, net.mac, 6);
    m->magic = htonl(DHCP_MAGIC);
    uint8_t *o = m->options;
    *o++ = OPTION_MESSAGE_TYPE; *o++ = 1; *o++ = type;
    if (type == DHCPREQUEST && keep == 0) {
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
    /* The first time from 0.0.0.0 to everyone: we have no address, and don't
       know the server's. */
    struct packet *p = udp_packet(message, length);
    return p != NULL && udp_send_from(addr_v4(keep), addr_v4(to), CLIENT_PORT, SERVER_PORT, p);
}

/* Held while asking, so that the thread and a command do not ask at once. */
static struct mutex dhcp_lock;
static bool give_way;               /* somebody sets a fixed address: stop asking */

/* Send `type` and wait up to `ms` for the reply we want. Tries 3 times. */
static bool ask(uint8_t type, uint8_t wanted, ip_addr requested, ip_addr server, ip_addr keep,
                ip_addr to, uint64_t ms) {
    for (int attempt = 0; attempt < 3; attempt++) {
        reply.wanted = wanted;
        __atomic_store_n(&reply.arrived, false, __ATOMIC_RELEASE);
        if (!send_message(type, requested, server, keep, to)) return false;
        uint64_t give_up = timer_ticks() + ms / 10;
        while (timer_ticks() < give_up) {
            if (__atomic_load_n(&reply.arrived, __ATOMIC_ACQUIRE)) return true;
            if (__atomic_load_n(&give_way, __ATOMIC_ACQUIRE)) return false;
            thread_sleep(10);
        }
    }
    return false;
}

/* The lease we have. */
static ip_addr lease_server;
static uint64_t lease_start;        /* timer tick */
static struct thread *lease_thread;

/* Use what the server's DHCPACK said. */
static void take_lease(void) {
    struct net_config next = {
        .address = reply.offered,
        .netmask = reply.netmask ? reply.netmask : IP(255, 255, 255, 0),
        .gateway = reply.router, .dns = reply.dns, .lease_seconds = reply.lease,
    };
    if (reply.server != 0) lease_server = reply.server;
    lease_start = timer_ticks();
    net_set_address(&next);
}

/* `again`: the thread tries once more, by itself, so say only what is new. */
static bool configure(bool again) {
    if (!udp_bind(CLIENT_PORT, got_reply, NULL)) return false;
    /* With no address, ip_receive takes any reply. The address we had comes
       back in net_set_address, or below: nobody is told that it went. */
    ip_addr old = __atomic_exchange_n(&net.address, 0, __ATOMIC_ACQ_REL);
    reply.xid = (uint32_t)random_u64();
    bool ok = false;
    char a[16], b[16], c[16], d[16];
    /* 1. DISCOVER: "is there a DHCP server?"  2. OFFER: "you can have this". */
    if (!ask(DHCPDISCOVER, DHCPOFFER, 0, 0, 0, 0xFFFFFFFF, 1000)) {
        if (!again && !give_way) kprintf("dhcp: no server answered\n");
    } else {
        ip_addr offered = reply.offered, server = reply.server;
        kprintf("dhcp: %s offers %s\n", ip_text(server, a), ip_text(offered, b));
        /* 3. REQUEST: "I'll take it".  4. ACK: "it's yours" (or NAK: "no"). */
        if (!ask(DHCPREQUEST, DHCPACK, offered, server, 0, 0xFFFFFFFF, 1000)) {
            kprintf("dhcp: no answer to our request\n");
        } else if (reply.type == DHCPNAK) {
            kprintf("dhcp: %s said no\n", ip_text(server, a));
        } else {
            ok = true;
        }
    }
    net.address = old;              /* keep the settings we had, or tell who used them */
    if (ok) {
        take_lease();
        kprintf("dhcp: address %s, netmask %s, gateway %s, DNS %s, lease %u s\n",
                ip_text(net.address, a), ip_text(net.netmask, b), ip_text(net.gateway, c),
                ip_text(net.dns, d), net.lease_seconds);
    }
    udp_unbind(CLIENT_PORT);
    return ok;
}

/* Ask `to` whether we may keep our address. */
static bool renew(ip_addr to) {
    ip_addr ours = net.address;
    if (ours == 0 || net.lease_seconds == 0 || !udp_bind(CLIENT_PORT, got_reply, NULL)) return false;
    reply.xid = (uint32_t)random_u64();
    bool ok = false;
    char a[16];
    if (ask(DHCPREQUEST, DHCPACK, 0, 0, ours, to, 1000)) {
        if (reply.type == DHCPNAK) {
            /* It is not ours any more: stop using it, and get another. */
            kprintf("dhcp: we may not keep %s\n", ip_text(ours, a));
            struct net_config none = { 0 };
            net_set_address(&none);
        } else {
            take_lease();
            kprintf("dhcp: renewed %s for %u s\n", ip_text(net.address, a), net.lease_seconds);
            ok = true;
        }
    }
    udp_unbind(CLIENT_PORT);
    return ok;
}

/* The times have changed: the thread should look at them. */
static void wake_lease_thread(void) {
    if (lease_thread != NULL && lease_thread != thread_current()) thread_unblock(lease_thread);
}

void dhcp_use_fixed(const struct net_config *config) {
    __atomic_store_n(&give_way, true, __ATOMIC_RELEASE);        /* whoever asks now, stops */
    mutex_lock(&dhcp_lock);
    give_way = false;
    net_set_address(config);
    mutex_unlock(&dhcp_lock);
    wake_lease_thread();
}

bool dhcp_configure(void) {
    mutex_lock(&dhcp_lock);
    bool ok = configure(false);
    mutex_unlock(&dhcp_lock);
    wake_lease_thread();
    return ok;
}

bool dhcp_renew(void) {
    mutex_lock(&dhcp_lock);
    bool ok = renew(lease_server);
    mutex_unlock(&dhcp_lock);
    wake_lease_thread();
    return ok;
}

uint32_t dhcp_seconds_left(void) {
    uint64_t past = (timer_ticks() - lease_start) / 100;
    uint32_t lease = net.lease_seconds;
    return lease != 0 && lease != FOREVER && past < lease ? (uint32_t)(lease - past) : 0;
}

static void lease_main(void *arg) {
    (void)arg;
    uint64_t wait = 0;              /* seconds; it ends early when the lease changes */
    uint64_t pause = 30;            /* between two tries to find a server */
    for (;;) {
        if (wait != 0) thread_block_timeout(wait * 1000000000ull);
        uint32_t lease = net.lease_seconds;
        if (net.fixed || lease == FOREVER) {        /* nothing to do until that changes */
            wait = 3600;
            continue;
        }
        if (lease == 0) {                           /* no server yet, or it took the address back */
            wait = pause;
            if (!e1000e_link_up()) continue;
            mutex_lock(&dhcp_lock);
            bool found = !net.fixed && net.lease_seconds == 0 && configure(true);
            mutex_unlock(&dhcp_lock);
            if (found) dns_save_config();
            else pause = pause < 240 ? pause * 2 : 300;     /* there may be none here at all */
            continue;
        }
        pause = 30;
        uint64_t past = (timer_ticks() - lease_start) / 100, half = lease / 2, late = lease - lease / 8;
        if (past < half) {
            wait = half - past;
            continue;
        }
        mutex_lock(&dhcp_lock);
        ip_addr dns = net.dns;
        bool ok = renew(past < late ? lease_server : 0xFFFFFFFF);
        if (!ok && past >= lease && net.lease_seconds != 0) {
            kprintf("dhcp: the lease ran out\n");
            struct net_config none = { 0 };
            net_set_address(&none);
        }
        mutex_unlock(&dhcp_lock);
        if (ok && net.dns != dns) dns_save_config();
        /* No answer: try again after half of the time that is left (RFC
           2131, 4.4.5), but not more than once a minute. */
        past = (timer_ticks() - lease_start) / 100;
        uint64_t end = past < late ? late : lease;
        wait = ok || past >= end ? 1 : (end - past) / 2;
        if (!ok && wait < 60) wait = end > past && end - past < 60 ? end - past : 60;
        if (net.lease_seconds == 0) wait = 1;
    }
}

void dhcp_init(void) {
    struct thread *t = thread_create_paused("dhcp", lease_main, NULL);
    if (t == NULL) return;
    lease_thread = t;
    thread_resume(t);
}
