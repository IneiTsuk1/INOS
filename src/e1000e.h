#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "packet.h"

/* Sending and receiving Ethernet frames with QEMU's e1000e network card,
   an Intel 82574L (step 46). msix.c found the card, reset it and set up
   its interrupts; this file gives it rings of packets to send from and
   receive into. The card reads and writes the packets themselves: nothing
   is copied here. It works out TCP's and UDP's checksums, and spreads what
   it receives over two queues by a hash of the addresses and ports, so
   that two CPUs can work at once and each connection stays in order. */

#define FRAME_MAX 1514              /* the largest Ethernet frame, without its CRC */
#define E1000E_RX_QUEUES 2

/* Set up the receive and transmit rings and switch them on. Call after
   msix_init. False if there is no card. */
bool e1000e_init(void);

bool e1000e_present(void);

/* Is the cable plugged in? (STATUS bit 1, LU.) */
bool e1000e_link_up(void);

/* The card's MAC address, which QEMU puts in receive address 0. */
void e1000e_mac(uint8_t mac[6]);

/* Also receive frames sent to this multicast address (for IPv6). */
void e1000e_accept_multicast(const uint8_t mac[6]);

/* Send one frame (destination MAC first, no CRC: the card adds it). Takes
   the packet over. False if it is too long, or far too many wait. */
bool e1000e_send(struct packet *p);

/* Hand every frame that has arrived in this queue (up to a ring's worth)
   to `deliver`, which takes the packet over. Returns how many there were.
   Only one thread for each queue. */
int e1000e_receive(int queue, void (*deliver)(struct packet *p));

/* That thread is done for now: allow the queue's interrupt again. False if
   another frame came meanwhile: receive once more before waiting. */
bool e1000e_receive_done(int queue);

/* Called by msix_interrupt: frames have arrived in this queue, or the card
   has sent some while others waited for room. */
void e1000e_receive_interrupt(int queue);
void e1000e_transmit_interrupt(void);

/* Frames sent and received, and frames dropped for want of room. */
void e1000e_counts(uint64_t *sent, uint64_t *received, uint64_t *dropped);

/* Frames received by each queue, interrupts for them, and packets whose
   checksum the card worked out. */
struct e1000e_stats {
    uint64_t queue_frames[E1000E_RX_QUEUES], queue_interrupts[E1000E_RX_QUEUES];
    uint64_t checksums, waited;
};
void e1000e_stats(struct e1000e_stats *out);
