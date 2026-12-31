#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "packet.h"

/* Network cards, whatever driver they have. The driver (e1000e.c) fills in a
   struct netdev and adds it; the network stack uses the functions below, and does
   not know which card it is. When frames arrive the driver calls net_wake (net.h)
   for their queue, which a thread then empties with `receive`.

   The network has one card and one address (struct net_config). The first card that
   is added is that one, and more are refused. */

#define FRAME_MAX 1514              /* the largest Ethernet frame, without its CRC */
#define NETDEV_MAX_QUEUES 2         /* receive queues, each with a thread of its own */

struct netdev;

/* What the card did since the start. */
struct netdev_stats {
    uint64_t sent, received;
    uint64_t dropped;               /* for want of room, or damaged */
    uint64_t checksums;             /* left to the card */
    uint64_t waited;                /* frames, for room */
    uint64_t queue_frames[NETDEV_MAX_QUEUES], queue_interrupts[NETDEV_MAX_QUEUES];
};

struct netdev_ops {
    /* Is the cable plugged in? */
    bool (*link_up)(struct netdev *n);

    /* Also receive frames sent to this multicast address (for IPv6). Others may
       come through as well. */
    void (*accept_multicast)(struct netdev *n, const uint8_t mac[6]);

    /* Send one frame (destination MAC first, no CRC). Takes the packet over, also
       if it fails. Never waits. If p->checksum_start is set, the card works that
       checksum out, or the driver calls packet_finish_checksum. */
    bool (*send)(struct netdev *n, struct packet *p);

    /* Hand every frame that has arrived in this queue (up to a ring's worth) to
       `deliver`, which takes the packet over. Returns how many there were. Only one
       thread for each queue. */
    int (*receive)(struct netdev *n, int queue, void (*deliver)(struct packet *p));

    /* That thread is done for now: allow the queue's interrupt again. False if
       another frame came meanwhile: receive once more before waiting. */
    bool (*receive_done)(struct netdev *n, int queue);

    void (*stats)(struct netdev *n, struct netdev_stats *out);
};

struct netdev {
    const char *model;              /* for people */
    uint8_t mac[6];
    int queues;                     /* receive queues, 1 to NETDEV_MAX_QUEUES */
    const struct netdev_ops *ops;
    void *driver;                   /* the driver's own */
    bool lost;                      /* netdev_lost: as if there were no card */
};

/* ---- For drivers ---- */

/* The card works, and `n` stays where it is. False if there is one already. */
bool netdev_add(struct netdev *n);
/* It was cut off, for good. */
void netdev_lost(struct netdev *n);

/* ---- For the rest of the kernel: the card, if there is one ----
   Without one these do nothing, and say 0 or false. */

bool netdev_present(void);
const char *netdev_model(void);
int netdev_queues(void);
void netdev_mac(uint8_t mac[6]);
bool netdev_link_up(void);
void netdev_accept_multicast(const uint8_t mac[6]);
bool netdev_send(struct packet *p);
int netdev_receive(int queue, void (*deliver)(struct packet *p));
bool netdev_receive_done(int queue);
void netdev_stats(struct netdev_stats *out);
/* The bytes of all frames, whatever the card: they are counted here. */
void netdev_received(const struct packet *p);       /* for whoever netdev_receive delivers to */
void netdev_traffic(uint64_t *sent, uint64_t *received);
