#include "neighbour.h"
#include "ipv6.h"
#include "lock.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "timer.h"

#define NEIGHBOURS   64
#define LIFETIME     6000           /* ticks: after 60 seconds, ask again: the machine
                                       may have gone, or have a new card */
#define ASK_AGAIN    100            /* ticks between questions */
#define MOST_ASKED   3              /* questions without an answer before giving up */
#define MOST_WAITING 16             /* packets kept for one neighbour */

enum state { UNUSED, ASKING, KNOWN };

static struct neighbour {
    enum state state;
    struct net_addr address;
    uint8_t mac[6];
    uint64_t learned, asked;        /* timer ticks */
    int questions;                  /* since the last answer */
    struct packet *first, *last;    /* waiting for the answer */
    int waiting;
} table[NEIGHBOURS];
static struct lock table_lock;      /* never held while sending */
LOCK_STATS(neighbours, &table_lock, "neighbours");
static uint64_t packets_waited, packets_given_up;

/* With table_lock held. */
static struct neighbour *find(struct net_addr address) {
    for (int i = 0; i < NEIGHBOURS; i++) {
        if (table[i].state != UNUSED && addr_equal(table[i].address, address)) return &table[i];
    }
    return NULL;
}

static void drop_waiting(struct neighbour *n) {
    while (n->first != NULL) {
        struct packet *p = n->first;
        n->first = p->next;
        packet_free(p);
        packets_given_up++;
    }
    n->last = NULL;
    n->waiting = 0;
}

/* A slot for a new one: a free one, or the one we heard from longest ago. */
static struct neighbour *add(struct net_addr address) {
    struct neighbour *slot = &table[0];
    for (int i = 0; i < NEIGHBOURS && slot->state != UNUSED; i++) {
        if (table[i].state == UNUSED || table[i].learned < slot->learned) slot = &table[i];
    }
    drop_waiting(slot);
    memset(slot, 0, sizeof(*slot));
    slot->state = ASKING;
    slot->address = address;
    slot->learned = timer_ticks();
    return slot;
}

static void ask(struct net_addr address) {
    if (addr_is_v4(address)) arp_ask(addr_v4_of(address));
    else ipv6_ask(address);
}

/* With table_lock held: is it time for a question about n? Counts it. */
static bool should_ask(struct neighbour *n) {
    uint64_t now = timer_ticks();
    if (n->state == KNOWN && now - n->learned < LIFETIME) return false;
    if (n->questions > 0 && now - n->asked < ASK_AGAIN) return false;
    if (n->state == KNOWN && n->questions >= MOST_ASKED) n->state = ASKING;     /* it has gone */
    n->questions++;
    n->asked = now;
    return true;
}

bool neighbour_send(struct net_addr hop, uint16_t type, struct packet *p) {
    uint8_t mac[6];
    struct packet *too_many = NULL;
    lock_acquire(&table_lock);
    struct neighbour *n = find(hop);
    if (n == NULL) n = add(hop);
    bool question = should_ask(n), known = n->state == KNOWN;
    if (known) {
        memcpy(mac, n->mac, 6);
    } else {
        p->next = NULL;
        if (n->last != NULL) n->last->next = p;
        else n->first = p;
        n->last = p;
        packets_waited++;
        if (++n->waiting > MOST_WAITING) {      /* the oldest is the least use now */
            too_many = n->first;
            n->first = too_many->next;
            n->waiting--;
            packets_given_up++;
        }
    }
    lock_release(&table_lock);
    packet_free(too_many);
    if (question) ask(hop);
    return known ? ethernet_send(mac, type, p) : true;
}

void neighbour_learned(struct net_addr address, const uint8_t mac[6], bool add_it) {
    lock_acquire(&table_lock);
    struct neighbour *n = find(address);
    if (n == NULL && add_it) n = add(address);
    struct packet *waiting = NULL;
    if (n != NULL) {
        memcpy(n->mac, mac, 6);
        n->state = KNOWN;
        n->learned = timer_ticks();
        n->questions = 0;
        waiting = n->first;
        n->first = n->last = NULL;
        n->waiting = 0;
    }
    lock_release(&table_lock);
    while (waiting != NULL) {
        struct packet *p = waiting;
        waiting = p->next;
        ethernet_send(mac, addr_is_v4(address) ? ETHERTYPE_IPV4 : ETHERTYPE_IPV6, p);
    }
}

bool neighbour_resolve(struct net_addr address, uint8_t mac[6], uint64_t ms) {
    uint64_t start = timer_ticks();
    for (;;) {
        lock_acquire(&table_lock);
        struct neighbour *n = find(address);
        if (n == NULL) n = add(address);
        bool known = n->state == KNOWN, question = should_ask(n);
        if (known) memcpy(mac, n->mac, 6);
        lock_release(&table_lock);
        if (question) ask(address);
        if (known) return true;
        if ((timer_ticks() - start) * 10 >= ms) return false;
        thread_sleep(10);
    }
}

void neighbour_forget(struct net_addr address) {
    lock_acquire(&table_lock);
    struct neighbour *n = find(address);
    if (n != NULL) {
        drop_waiting(n);
        n->state = UNUSED;
    }
    lock_release(&table_lock);
}

void neighbour_forget_all(void) {
    lock_acquire(&table_lock);
    for (int i = 0; i < NEIGHBOURS; i++) {
        drop_waiting(&table[i]);
        table[i].state = UNUSED;
    }
    lock_release(&table_lock);
}

void neighbour_tick(void) {
    for (int i = 0; i < NEIGHBOURS; i++) {
        struct neighbour *n = &table[i];
        if (__atomic_load_n(&n->state, __ATOMIC_RELAXED) != ASKING) continue;
        lock_acquire(&table_lock);
        struct net_addr address = n->address;
        bool question = false;
        if (n->state == ASKING && timer_ticks() - n->asked >= ASK_AGAIN) {
            if (n->questions >= MOST_ASKED) {
                drop_waiting(n);                /* nobody there */
                n->state = UNUSED;
            } else {
                question = should_ask(n);
            }
        }
        lock_release(&table_lock);
        if (question) ask(address);
    }
}

void neighbour_list(void) {
    char address[INET_TEXT], mac[18];
    for (int i = 0; i < NEIGHBOURS; i++) {
        lock_acquire(&table_lock);
        struct neighbour copy = table[i];       /* print without the lock */
        lock_release(&table_lock);
        if (copy.state == UNUSED) continue;
        uint64_t age = (timer_ticks() - copy.learned) / 100;
        if (copy.state == ASKING) kprintf("%s - asking %lu\n", addr_text(copy.address, address), age);
        else kprintf("%s %s known %lu\n", addr_text(copy.address, address), mac_text(copy.mac, mac), age);
    }
}
