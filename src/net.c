#include "net.h"
#include "e1000e.h"
#include "thread.h"
#include "timer.h"
#include "string.h"
#include "print.h"
#include "lock.h"
#include "ip.h"

/* QEMU's "user" network: QEMU itself plays a router at 10.0.2.2, and
   hands out 10.0.2.15 to the first machine that asks. Since step 48 we
   ask, with DHCP; these are only used if nobody answers. */
struct net_config net = {
    .address = IP(10, 0, 2, 15),
    .netmask = IP(255, 255, 255, 0),
    .gateway = IP(10, 0, 2, 2),
};

const uint8_t broadcast_mac[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static struct thread *net_thread;

/* ---- Ethernet ------------------------------------------------------------ */

bool ethernet_send(const uint8_t mac[6], uint16_t type, uint8_t *frame, size_t length) {
    struct ethernet_header *h = (struct ethernet_header *)frame;
    memcpy(h->destination, mac, 6);
    memcpy(h->source, net.mac, 6);
    h->type = htons(type);
    length += ETHERNET_HEADER;
    if (length < 60) {                          /* the shortest frame Ethernet allows */
        memset(frame + length, 0, 60 - length);
        length = 60;
    }
    return e1000e_send(frame, length);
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
#define ARP_ENTRIES 16
#define ARP_LIFETIME 6000           /* ticks: forget an answer after 60 seconds */

static struct arp_entry {
    ip_addr ip;
    uint8_t mac[6];
    bool used;
    uint64_t learned;               /* timer tick when we last heard from it */
} arp_table[ARP_ENTRIES];
static int arp_oldest;              /* replace entries round-robin when full */
static struct lock arp_lock;
LOCK_STATS(arp, &arp_lock, "arp");

/* An entry is only trusted for ARP_LIFETIME: the machine may have gone,
   or a new card may now have its address. Then we ask again. */
static bool arp_fresh(const struct arp_entry *e) {
    return e->used && timer_ticks() - e->learned < ARP_LIFETIME;
}

static void arp_remember(ip_addr ip, const uint8_t mac[6]) {
    lock_acquire(&arp_lock);
    struct arp_entry *slot = NULL;
    for (int i = 0; i < ARP_ENTRIES; i++) {
        if (arp_table[i].used && arp_table[i].ip == ip) slot = &arp_table[i];
    }
    for (int i = 0; i < ARP_ENTRIES && slot == NULL; i++) {
        if (!arp_fresh(&arp_table[i])) slot = &arp_table[i];    /* a free or expired one */
    }
    if (slot == NULL) {
        slot = &arp_table[arp_oldest];
        arp_oldest = (arp_oldest + 1) % ARP_ENTRIES;
    }
    slot->ip = ip;
    memcpy(slot->mac, mac, 6);
    slot->used = true;
    slot->learned = timer_ticks();
    lock_release(&arp_lock);
}

static bool arp_lookup(ip_addr ip, uint8_t mac[6]) {
    lock_acquire(&arp_lock);
    bool found = false;
    for (int i = 0; i < ARP_ENTRIES; i++) {
        if (arp_fresh(&arp_table[i]) && arp_table[i].ip == ip) {
            memcpy(mac, arp_table[i].mac, 6);
            found = true;
        }
    }
    lock_release(&arp_lock);
    return found;
}

static void arp_send(uint16_t operation, const uint8_t to_mac[6], const uint8_t target_mac[6],
                     ip_addr target_ip) {
    uint8_t frame[FRAME_MAX];
    struct arp_packet *a = (struct arp_packet *)(frame + ETHERNET_HEADER);
    a->hardware_type = htons(1);
    a->protocol_type = htons(ETHERTYPE_IPV4);
    a->hardware_size = 6;
    a->protocol_size = 4;
    a->operation = htons(operation);
    memcpy(a->sender_mac, net.mac, 6);
    a->sender_ip = htonl(net.address);
    memcpy(a->target_mac, target_mac, 6);
    a->target_ip = htonl(target_ip);
    ethernet_send(to_mac, ETHERTYPE_ARP, frame, sizeof(*a));
}

void arp_forget(ip_addr ip) {
    lock_acquire(&arp_lock);
    for (int i = 0; i < ARP_ENTRIES; i++) {
        if (arp_table[i].ip == ip) arp_table[i].used = false;
    }
    lock_release(&arp_lock);
}

/* ---- Frames waiting for an ARP answer (step 47) ------------------------------ */

/* Only the net thread uses these, so they need no lock. */
#define WAITING_FRAMES 4
static struct waiting_frame {
    bool used;
    ip_addr hop;
    uint64_t since;                 /* timer tick when it started waiting */
    size_t length;
    uint8_t frame[FRAME_MAX];
} waiting[WAITING_FRAMES];
static uint64_t frames_waited;

static bool keep_frame(ip_addr hop, const uint8_t *frame, size_t length) {
    for (int i = 0; i < WAITING_FRAMES; i++) {
        struct waiting_frame *w = &waiting[i];
        /* A free slot, or one that waited a second for nothing. */
        if (!w->used || timer_ticks() - w->since > 100) {
            w->used = true;
            w->hop = hop;
            w->since = timer_ticks();
            w->length = length;
            memcpy(w->frame, frame, ETHERNET_HEADER + length);
            frames_waited++;
            return true;
        }
    }
    return false;                   /* all full: drop it */
}

static void send_waiting(ip_addr hop, const uint8_t mac[6]) {
    for (int i = 0; i < WAITING_FRAMES; i++) {
        struct waiting_frame *w = &waiting[i];
        if (w->used && w->hop == hop) {
            ethernet_send(mac, ETHERTYPE_IPV4, w->frame, w->length);
            w->used = false;
        }
    }
}

static void arp_receive(const uint8_t *data, size_t length) {
    if (length < sizeof(struct arp_packet)) return;
    const struct arp_packet *a = (const struct arp_packet *)data;
    if (ntohs(a->hardware_type) != 1 || ntohs(a->protocol_type) != ETHERTYPE_IPV4) return;
    ip_addr sender = ntohl(a->sender_ip), target = ntohl(a->target_ip);
    if (target != net.address) return;          /* not about us */
    /* Whoever asked or answered, we now know their MAC address. */
    arp_remember(sender, a->sender_mac);
    send_waiting(sender, a->sender_mac);        /* frames that waited for it (step 47) */
    if (ntohs(a->operation) == ARP_REQUEST) {
        arp_send(ARP_REPLY, a->sender_mac, a->sender_mac, sender);
    }
}

bool arp_resolve(ip_addr ip, uint8_t mac[6], uint64_t ms) {
    if (arp_lookup(ip, mac)) return true;
    /* The net thread must not wait: it is the one that would receive the
       answer. It asks, and gives up on this packet (step 47). */
    if (thread_current() == net_thread) ms = 0;
    static const uint8_t unknown[6] = { 0 };
    uint64_t start = timer_ticks();
    uint64_t asked = 0;
    do {
        if (asked == 0 || timer_ticks() - asked >= 50) {    /* ask every half second */
            arp_send(ARP_REQUEST, broadcast_mac, unknown, ip);
            asked = timer_ticks();
        }
        if (ms == 0) break;
        thread_sleep(10);
        if (arp_lookup(ip, mac)) return true;
    } while ((timer_ticks() - start) * 10 < ms);
    return false;
}

bool net_send_ipv4(ip_addr hop, uint8_t *frame, size_t length) {
    uint8_t mac[6];
    if (thread_current() != net_thread) {
        if (!arp_resolve(hop, mac, 1000)) return false;
        return ethernet_send(mac, ETHERTYPE_IPV4, frame, length);
    }
    if (arp_resolve(hop, mac, 0)) return ethernet_send(mac, ETHERTYPE_IPV4, frame, length);
    /* arp_resolve has sent the question; keep the frame for the answer. */
    return keep_frame(hop, frame, length);
}

void arp_list(void) {
    char ip_buffer[16], mac_buffer[18];
    lock_acquire(&arp_lock);
    struct arp_entry copy[ARP_ENTRIES];
    uint64_t now = timer_ticks();
    memcpy(copy, arp_table, sizeof(copy));      /* print without holding the lock */
    lock_release(&arp_lock);
    bool any = false;
    for (int i = 0; i < ARP_ENTRIES; i++) {
        if (!arp_fresh(&copy[i])) continue;
        kprintf("  %s  is at  %s  (%lu s ago)\n", ip_text(copy[i].ip, ip_buffer),
                mac_text(copy[i].mac, mac_buffer), (now - copy[i].learned) / 100);
        any = true;
    }
    if (!any) kprintf("  (empty)\n");
    if (frames_waited != 0) kprintf("  frames kept until ARP answered: %lu\n", frames_waited);
}

/* ---- The net thread -------------------------------------------------------- */

/* One frame from the card: look at its type and pass it on. */
static void deliver(const uint8_t *frame, size_t length) {
    if (length < ETHERNET_HEADER) return;
    const struct ethernet_header *h = (const struct ethernet_header *)frame;
    const uint8_t *data = frame + ETHERNET_HEADER;
    length -= ETHERNET_HEADER;
    switch (ntohs(h->type)) {
    case ETHERTYPE_ARP: arp_receive(data, length); break;
    case ETHERTYPE_IPV4: ip_receive(data, length); break;   /* step 47 */
    default: break;                 /* not a protocol we speak */
    }
}

/* Frames are handled here, not in the interrupt handler: replying takes
   locks and can wait for the card. The interrupt only wakes us. */
static void net_main(void *arg) {
    (void)arg;
    for (;;) {
        while (e1000e_receive(deliver) > 0) { }
        thread_block();             /* until net_wake */
    }
}

void net_wake(void) {
    if (net_thread != NULL) thread_unblock(net_thread);
}

void net_init(void) {
    e1000e_mac(net.mac);
    net_thread = thread_create_paused("net", net_main, NULL);
    if (net_thread != NULL) thread_resume(net_thread);
}

/* ---- Addresses as text ------------------------------------------------------ */

bool ip_parse(const char *text, ip_addr *out) {
    ip_addr result = 0;
    for (int part = 0; part < 4; part++) {
        if (*text < '0' || *text > '9') return false;
        uint32_t value = 0;
        while (*text >= '0' && *text <= '9') {
            value = value * 10 + (*text++ - '0');
            if (value > 255) return false;
        }
        result = (result << 8) | value;
        if (part < 3 && *text++ != '.') return false;
    }
    if (*text != '\0') return false;
    *out = result;
    return true;
}

static char *put_number(char *p, uint32_t value) {
    char digits[4];
    int n = 0;
    do { digits[n++] = '0' + value % 10; value /= 10; } while (value);
    while (n) *p++ = digits[--n];
    return p;
}

const char *ip_text(ip_addr a, char buffer[16]) {
    char *p = buffer;
    for (int part = 3; part >= 0; part--) {
        p = put_number(p, (a >> (8 * part)) & 0xFF);
        if (part) *p++ = '.';
    }
    *p = '\0';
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
