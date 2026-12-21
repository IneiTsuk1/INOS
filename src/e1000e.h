#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Sending and receiving Ethernet frames with QEMU's e1000e network card,
   an Intel 82574L (step 46). msix.c found the card, reset it and set up
   its interrupts; this file gives it rings of buffers to send from and
   receive into. */

#define FRAME_MAX 1514              /* the largest Ethernet frame, without its CRC */

/* Set up the receive and transmit rings and switch them on. Call after
   msix_init. False if there is no card. */
bool e1000e_init(void);

bool e1000e_present(void);

/* Is the cable plugged in? (STATUS bit 1, LU.) */
bool e1000e_link_up(void);

/* The card's MAC address, which QEMU puts in receive address 0. */
void e1000e_mac(uint8_t mac[6]);

/* Send one frame (destination MAC first, no CRC: the card adds it).
   False if it is too long, or the ring is full. */
bool e1000e_send(const void *frame, size_t length);

/* Hand every frame that has arrived to `deliver`, then give the buffers
   back to the card. Returns how many there were. */
int e1000e_receive(void (*deliver)(const uint8_t *frame, size_t length));

/* Called by msix_interrupt when the receive queue's interrupt comes. */
void e1000e_receive_interrupt(void);

/* Frames sent and received, and frames dropped because the ring was full. */
void e1000e_counts(uint64_t *sent, uint64_t *received, uint64_t *dropped);
