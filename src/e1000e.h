#pragma once
#include "driver.h"

/* Sending and receiving Ethernet frames with QEMU's e1000e network card,
   an Intel 82574L (step 46). msix.c resets the card and sets up
   its interrupts; this file gives it rings of packets to send from and
   receive into. The card reads and writes the packets themselves: nothing
   is copied here. It works out TCP's and UDP's checksums, and spreads what
   it receives over two queues by a hash of the addresses and ports, so
   that two CPUs can work at once and each connection stays in order. The network
   stack uses it through netdev.h. */

#define E1000E_RX_QUEUES 2

extern const struct driver e1000e_driver;

/* Called by msix_interrupt: frames have arrived in this queue, or the card
   has sent some while others waited for room. */
void e1000e_receive_interrupt(int queue);
void e1000e_transmit_interrupt(void);
