#include "e1000e.h"
#include "dma.h"
#include "ip.h"
#include "msix.h"
#include "net.h"
#include "netdev.h"
#include "memory.h"
#include "print.h"
#include "random.h"
#include "string.h"
#include "lock.h"
#include "inos/errno.h"

/* More of the card's registers (Intel 82574 datasheet, chapter 10). */
#define REG_CTRL   0x0000
#define REG_STATUS 0x0008           /* bit 1: the link is up                */
#define REG_IMS    0x00D0           /* write: allow these interrupt causes  */
#define REG_IMC    0x00D8           /* write: mask them                     */
#define REG_RCTL   0x0100           /* receive control                      */
#define REG_TCTL   0x0400           /* transmit control                     */
#define REG_TIPG   0x0410           /* gaps between frames                  */
#define RX_QUEUE   0x0100           /* add for the second receive queue     */
#define REG_RDBAL  0x2800           /* receive ring: address (low, high),   */
#define REG_RDBAH  0x2804           /*   length in bytes, head and tail     */
#define REG_RDLEN  0x2808
#define REG_RDH    0x2810
#define REG_RDT    0x2818
#define REG_TDBAL  0x3800           /* the same for the transmit ring       */
#define REG_TDBAH  0x3804
#define REG_TDLEN  0x3808
#define REG_TDH    0x3810
#define REG_TDT    0x3818
#define REG_RXCSUM 0x5000           /* receive checksums                    */
#define REG_RFCTL  0x5008           /* receive filters: the descriptor type */
#define REG_MTA    0x5200           /* 128 words: a bit for each hash of a multicast MAC */
#define REG_RAL0   0x5400           /* receive address 0: our MAC address   */
#define REG_RAH0   0x5404
#define REG_MRQC   0x5818           /* receive-side scaling                 */
#define REG_RETA   0x5C00           /* 128 bytes: which queue for each hash */
#define REG_RSSRK  0x5C80           /* 40 bytes: the hash's key             */

#define CTRL_SLU   (1u << 6)        /* set link up                          */
#define RCTL_EN    (1u << 1)        /* receive enable                       */
#define RCTL_BAM   (1u << 15)       /* accept broadcast frames too          */
#define RCTL_SECRC (1u << 26)       /* strip the CRC; buffer size 00 = 2048 */
#define TCTL_EN    (1u << 1)        /* transmit enable                      */
#define TCTL_PSP   (1u << 3)        /* pad short frames to 64 bytes         */
#define RFCTL_EXTEN (1u << 15)      /* extended receive descriptors         */
#define RXCSUM_IP  (1u << 8)        /* check IPv4 headers,                  */
#define RXCSUM_TCP (1u << 9)        /* and TCP and UDP                      */
#define RXCSUM_PCSD (1u << 13)      /* the descriptor holds the RSS hash    */
#define MRQC_ENABLE 1u
#define MRQC_HASHES (0x1Fu << 16)   /* over TCP/IPv4, IPv4, and three for IPv6 */

static const uint32_t rx_cause[E1000E_RX_QUEUES] = { 1u << 20, 1u << 21 };     /* as in msix.c */
#define TX_CAUSE   (1u << 22)

/* "Extended" receive descriptors: we write an address, and the card writes
   back what it received over it. Receive-side scaling needs this kind. */
union rx_desc {
    struct {
        uint64_t address;
        uint64_t zero;              /* status is in here: 0 until the card is done */
    } ask;
    struct {
        uint32_t queues;
        uint32_t hash;
        uint32_t status;            /* and errors, from bit 20 */
        uint16_t length;
        uint16_t vlan;
    } done;
};
_Static_assert(sizeof(union rx_desc) == 16, "a receive descriptor is 16 bytes");

#define RX_DONE      0x01           /* the card is done with it */
#define RX_LAST      0x02           /* end of packet: all of it is in this one */
#define RX_UNCHECKED 0x04           /* it did not look at the checksums */
#define RX_UDP_OK    0x10
#define RX_TCP_OK    0x20
#define RX_BAD       (1u << 24 | 1u << 25 | 1u << 26 | 1u << 31)   /* damaged on the wire */
#define RX_BAD_SUM   (1u << 29 | 1u << 30)      /* TCP or UDP, and IPv4 */

/* A transmit descriptor is a frame, or a "context": where the checksums of
   the frames after it are. */
union tx_desc {
    struct {
        uint64_t address;
        uint32_t command;           /* and the length, in the low 20 bits */
        uint32_t status;            /* bit 0: sent. We set bits 8 and 9: do checksums */
    } data;
    struct {
        uint8_t ip_start, ip_offset;
        uint16_t ip_end;
        uint8_t start, offset;      /* add up from `start`, put the sum at `offset` */
        uint16_t end;               /* 0: up to the end of the packet */
        uint32_t command;
        uint32_t segment;
    } context;
};
_Static_assert(sizeof(union tx_desc) == 16, "a transmit descriptor is 16 bytes");

#define TX_DATA    (1u << 20)       /* the type: a frame                     */
#define TX_EOP     (1u << 24)       /* end of packet: this is the last piece */
#define TX_IFCS    (1u << 25)       /* insert the CRC                        */
#define TX_RS      (1u << 27)       /* report status: set "sent"             */
#define TX_DEXT    (1u << 29)       /* not the old kind of descriptor        */
#define TX_C_TCP   (1u << 24)       /* context: TCP (else UDP), IPv4 (else IPv6) */
#define TX_C_IPV4  (1u << 25)
#define TX_SENT    1u
#define TX_SUM     (2u << 8)

#define RING_SIZE    256            /* descriptors in each ring: a page */
#define RX_BUFFER    2048           /* what the card may write to each (RCTL)  */
#define RETURN_AFTER 32             /* tell the card about empty buffers in batches: each
                                       write to it is slow, most of all in QEMU */
#define MOST_WAITING 1024           /* frames kept while the transmit ring is full */

struct rx_queue {
    volatile union rx_desc *ring;
    struct packet *packets[RING_SIZE];
    uint32_t next;                  /* the next descriptor the card fills */
    uint32_t returned;              /* the tail, as the card knows it     */
    uint64_t frames, interrupts;
};

static volatile uint32_t *regs;
static struct device_guard *guard;
static volatile bool ready;         /* the rings are there: interrupts are looked at */
static volatile bool lost;          /* it was cut off */
static struct rx_queue rx[E1000E_RX_QUEUES];
static uint64_t dropped, received_bad;

static struct lock tx_lock;         /* guards everything below */
LOCK_STATS(e1000e_tx, &tx_lock, "e1000e send");
static volatile union tx_desc *tx_ring;
static struct packet *tx_packets[RING_SIZE];    /* what each descriptor sends; NULL: a context */
static uint32_t tx_next, tx_clean;  /* the next we fill; the oldest not given back */
static uint32_t tx_context;         /* the last context we sent: 0 none */
static struct packet *tx_first, *tx_last;       /* waiting for room in the ring */
static uint32_t tx_waiting;
static uint64_t sent, checksums, waited;

static uint32_t reg_read(uint32_t reg) { return regs[reg / 4]; }
static void reg_write(uint32_t reg, uint32_t value) { regs[reg / 4] = value; }

static void rx_give(struct rx_queue *q, uint32_t i, struct packet *p) {
    q->packets[i] = p;
    q->ring[i].ask.zero = 0;
    q->ring[i].ask.address = packet_physical(p);
}

/* The hash's key, and which queue each hash goes to: half to each. The key
   is random, so that nobody outside can aim everything at one queue. */
static void init_scaling(void) {
    for (uint32_t i = 0; i < 10; i++) reg_write(REG_RSSRK + 4 * i, (uint32_t)random_u64());
    for (uint32_t i = 0; i < 32; i++) reg_write(REG_RETA + 4 * i, 0x80008000);      /* bit 7: the queue */
    reg_write(REG_RXCSUM, RXCSUM_IP | RXCSUM_TCP | RXCSUM_PCSD);
    reg_write(REG_MRQC, MRQC_ENABLE | MRQC_HASHES);
}

static bool in_use(void) {
    return ready && !lost;
}

static bool link_up(struct netdev *n) {
    (void)n;
    return (reg_read(REG_STATUS) & 2) != 0;
}

/* The card's MAC address, which QEMU puts in receive address 0. */
static void read_mac(uint8_t mac[6]) {
    uint32_t low = reg_read(REG_RAL0), high = reg_read(REG_RAH0);
    for (int i = 0; i < 4; i++) mac[i] = low >> (8 * i);
    mac[4] = high;
    mac[5] = high >> 8;
}

static void accept_multicast(struct netdev *n, const uint8_t mac[6]) {
    (void)n;
    /* A 12-bit hash: the top bits of the address (datasheet, 7.1.1.3). It
       lets some others through as well; ipv6.c looks at the real address. */
    uint32_t hash = ((uint32_t)mac[5] << 4 | mac[4] >> 4) & 0xFFF;
    uint32_t reg = REG_MTA + 4 * (hash >> 5);
    reg_write(reg, reg_read(reg) | 1u << (hash & 31));
}

/* ---- Sending ------------------------------------------------------------------ */

/* With tx_lock held: give back the packets the card has sent. */
static void tx_reclaim(void) {
    while (tx_clean != tx_next) {
        uint32_t i = tx_clean;
        if (tx_packets[i] == NULL) i = (i + 1) % RING_SIZE;     /* a context: look at its frame */
        if (!(tx_ring[i].data.status & TX_SENT)) break;
        packet_free(tx_packets[i]);
        tx_packets[i] = NULL;
        tx_clean = (i + 1) % RING_SIZE;
    }
}

static uint32_t tx_room(void) {
    return (tx_clean + RING_SIZE - tx_next - 1) % RING_SIZE;
}

/* With tx_lock held and room for two descriptors: put `p` in the ring. The
   card sees it once the tail moves. */
static void tx_add(struct packet *p) {
    uint32_t options = 0;
    if (p->checksum_start != NULL) {
        uint8_t start = (uint8_t)(p->checksum_start - p->data);
        const struct ethernet_header *h = (const struct ethernet_header *)p->data;
        bool v4 = ntohs(h->type) == ETHERTYPE_IPV4, tcp = p->checksum_offset == 16;
        /* The card remembers the last context, and most frames want the same. */
        uint32_t context = 1u << 31 | (uint32_t)v4 << 9 | (uint32_t)tcp << 8 | start;
        if (context != tx_context) {
            volatile union tx_desc *c = &tx_ring[tx_next];
            c->context.ip_start = ETHERNET_HEADER;
            c->context.ip_offset = ETHERNET_HEADER + 10;        /* not used: ip_send does this one */
            c->context.ip_end = (uint16_t)(start - 1);
            c->context.start = start;
            c->context.offset = (uint8_t)(start + p->checksum_offset);
            c->context.end = 0;
            c->context.segment = 0;
            c->context.command = TX_DEXT | (tcp ? TX_C_TCP : 0) | (v4 ? TX_C_IPV4 : 0);
            tx_packets[tx_next] = NULL;
            tx_next = (tx_next + 1) % RING_SIZE;
            tx_context = context;
        }
        options = TX_SUM;
        checksums++;
    }
    volatile union tx_desc *d = &tx_ring[tx_next];
    d->data.address = packet_physical(p);
    d->data.status = options;
    d->data.command = p->length | TX_DATA | TX_EOP | TX_IFCS | TX_RS | TX_DEXT;
    tx_packets[tx_next] = p;
    tx_next = (tx_next + 1) % RING_SIZE;
    sent++;
}

static void tx_tell(void) {
    /* Make sure the card sees the descriptors before the new tail. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    reg_write(REG_TDT, tx_next);                /* "there is more to send" */
}

static bool send(struct netdev *n, struct packet *p) {
    (void)n;
    lock_acquire(&tx_lock);
    if (lost) {
        lock_release(&tx_lock);
        packet_free(p);
        return false;
    }
    if (tx_room() < RING_SIZE / 2) tx_reclaim();
    if (tx_first == NULL && tx_room() >= 2) {
        tx_add(p);
        tx_tell();
        lock_release(&tx_lock);
        return true;
    }
    if (tx_waiting >= MOST_WAITING) {
        dropped++;
        lock_release(&tx_lock);
        packet_free(p);
        return false;
    }
    /* Full: keep it, and ask for an interrupt when the card has sent some. */
    p->next = NULL;
    if (tx_first == NULL) tx_first = p;
    else tx_last->next = p;
    tx_last = p;
    tx_waiting++;
    waited++;
    reg_write(REG_IMS, TX_CAUSE);
    lock_release(&tx_lock);
    return true;
}

void e1000e_transmit_interrupt(void) {
    if (!in_use()) return;
    lock_acquire(&tx_lock);
    tx_reclaim();
    bool any = false;
    while (tx_first != NULL && tx_room() >= 2) {
        struct packet *p = tx_first;
        tx_first = p->next;
        tx_waiting--;
        tx_add(p);
        any = true;
    }
    if (any) tx_tell();
    if (tx_first == NULL) reg_write(REG_IMC, TX_CAUSE);
    lock_release(&tx_lock);
}

/* ---- Receiving ---------------------------------------------------------------- */

static int receive(struct netdev *n, int queue, void (*deliver)(struct packet *p)) {
    (void)n;
    struct rx_queue *q = &rx[queue];
    int count = 0;
    /* Only this queue's net thread calls this, so no lock. */
    while (count < RING_SIZE) {
        uint32_t i = q->next, status = q->ring[i].done.status;
        if (!(status & RX_DONE)) break;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);    /* read the length after "done" */
        uint32_t length = q->ring[i].done.length;
        struct packet *p = q->packets[i];
        bool good = (status & RX_LAST) && !(status & RX_BAD) && length >= ETHERNET_HEADER && length <= FRAME_MAX;
        /* Too long can be the sender's fault, but more than the buffer holds is the card's. */
        if (length > RX_BUFFER) guard_strike(guard, "received more than fits in a buffer");
        /* A new packet takes its place; without one this frame is dropped,
           and its packet used again. */
        struct packet *fresh = good ? packet_alloc_receive() : NULL;
        if (fresh != NULL) {
            p->length = length;
            p->checksum_ok = !(status & (RX_UNCHECKED | RX_BAD_SUM)) && (status & (RX_TCP_OK | RX_UDP_OK));
        } else {
            __atomic_add_fetch(good ? &dropped : &received_bad, 1, __ATOMIC_RELAXED);
        }
        rx_give(q, i, fresh != NULL ? fresh : p);
        q->next = (i + 1) % RING_SIZE;
        /* Give the buffers back: the last one is the new tail, one behind next. */
        if ((i + RING_SIZE - q->returned) % RING_SIZE >= RETURN_AFTER) {
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            reg_write(REG_RDT + (uint32_t)queue * RX_QUEUE, i);
            q->returned = i;
        }
        count++;
        if (fresh != NULL) {
            q->frames++;
            deliver(p);
        }
    }
    return count;
}

static bool receive_done(struct netdev *n, int queue) {
    (void)n;
    struct rx_queue *q = &rx[queue];
    reg_write(REG_IMS, rx_cause[queue]);
    /* One that came just before may have been counted as told already. */
    if (!(q->ring[q->next].done.status & RX_DONE)) return true;
    reg_write(REG_IMC, rx_cause[queue]);
    return false;
}

void e1000e_receive_interrupt(int queue) {
    if (!in_use()) return;
    reg_write(REG_IMC, rx_cause[queue]);        /* quiet, until receive_done */
    rx[queue].interrupts++;
    net_wake(queue);                            /* let its net thread do the work */
}

static void stats(struct netdev *n, struct netdev_stats *out) {
    (void)n;
    out->sent = sent;
    out->dropped = dropped + received_bad;
    out->checksums = checksums;
    out->waited = waited;
    for (int i = 0; i < E1000E_RX_QUEUES; i++) {
        out->received += rx[i].frames;
        out->queue_frames[i] = rx[i].frames;
        out->queue_interrupts[i] = rx[i].interrupts;
    }
}

/* ---- Starting ----------------------------------------------------------------- */

static const struct netdev_ops ops = {
    .link_up = link_up, .accept_multicast = accept_multicast, .send = send,
    .receive = receive, .receive_done = receive_done, .stats = stats,
};
static struct netdev card = { .model = "Intel 82574L", .queues = E1000E_RX_QUEUES, .ops = &ops };

/* The card was cut off. From here on it is as if there were none; what it had
   still to send nobody will. */
static void card_lost(struct device *d) {
    (void)d;
    netdev_lost(&card);
    lock_acquire(&tx_lock);
    lost = true;
    for (uint32_t i = 0; i < RING_SIZE; i++) {
        packet_free(tx_packets[i]);
        tx_packets[i] = NULL;
    }
    tx_clean = tx_next;
    while (tx_first != NULL) {
        struct packet *p = tx_first;
        tx_first = p->next;
        packet_free(p);
    }
    tx_waiting = 0;
    lock_release(&tx_lock);
    kprintf_error("e1000e: going on without a network card\n");
}

static int probe(struct device *d) {
    if (guard != NULL || netdev_present()) return -ENODEV;     /* one card is all that this file and net.c know */
    if (!msix_init(d)) return -EIO;
    regs = msix_card_registers();
    guard = d->guard;

    uint64_t rx_phys[E1000E_RX_QUEUES], tx_phys;
    tx_ring = dma_alloc(guard, 1, PAGE_SIZE, &tx_phys);
    if (tx_ring == NULL || !packet_let_reach(guard)) return -ENOMEM;
    for (int n = 0; n < E1000E_RX_QUEUES; n++) {
        rx[n].ring = dma_alloc(guard, 1, PAGE_SIZE, &rx_phys[n]);
        if (rx[n].ring == NULL) return -ENOMEM;
        for (uint32_t i = 0; i < RING_SIZE; i++) {
            struct packet *p = packet_alloc_receive();
            if (p == NULL) return -ENOMEM;
            rx_give(&rx[n], i, p);
        }
    }

    reg_write(REG_CTRL, reg_read(REG_CTRL) | CTRL_SLU);
    for (uint32_t i = 0; i < 128; i++) reg_write(REG_MTA + 4 * i, 0);

    /* Receive: the card owns every descriptor from head up to, but not
       including, tail. Giving it all but one leaves head == tail meaning
       "empty", never "full". */
    reg_write(REG_RFCTL, reg_read(REG_RFCTL) | RFCTL_EXTEN);
    init_scaling();
    for (uint32_t n = 0; n < E1000E_RX_QUEUES; n++) {
        reg_write(REG_RDBAL + n * RX_QUEUE, (uint32_t)rx_phys[n]);
        reg_write(REG_RDBAH + n * RX_QUEUE, (uint32_t)(rx_phys[n] >> 32));
        reg_write(REG_RDLEN + n * RX_QUEUE, RING_SIZE * sizeof(union rx_desc));
        reg_write(REG_RDH + n * RX_QUEUE, 0);
    }
    reg_write(REG_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);
    for (uint32_t n = 0; n < E1000E_RX_QUEUES; n++) {
        rx[n].returned = RING_SIZE - 1;
        reg_write(REG_RDT + n * RX_QUEUE, RING_SIZE - 1);
    }

    /* Transmit: empty, head == tail. We add frames at the tail. */
    reg_write(REG_TDBAL, (uint32_t)tx_phys);
    reg_write(REG_TDBAH, (uint32_t)(tx_phys >> 32));
    reg_write(REG_TDLEN, RING_SIZE * sizeof(union tx_desc));
    reg_write(REG_TDH, 0);
    reg_write(REG_TDT, 0);
    /* We look for ourselves which frames have been sent, when we need the
       room: no interrupt for each. */
    reg_write(REG_IMC, TX_CAUSE);
    /* Collision threshold 15 and distance 63 (bits 4-11 and 12-21) only
       matter on half-duplex links, but the datasheet asks for them. */
    reg_write(REG_TCTL, TCTL_EN | TCTL_PSP | (15u << 4) | (63u << 12));
    /* Gaps between frames: Linux's e1000e uses 8, 8 and 6 on copper. */
    reg_write(REG_TIPG, 8 | (8u << 10) | (6u << 20));
    read_mac(card.mac);
    if (!netdev_add(&card)) return -EBUSY;
    ready = true;
    return 0;
}

static const struct driver_match matches[] = { MATCH_ID(0x8086, 0x10d3), { 0 } };    /* the 82574L */

const struct driver e1000e_driver = {
    .name = "e1000e", .class = DRIVER_NETWORK, .needs = DRIVER_REGISTERS | DRIVER_DMA | DRIVER_INTERRUPTS,
    .matches = matches, .probe = probe, .lost = card_lost,
};

