#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "net.h"

/* DHCP (step 48): ask the network for an address, a netmask, a gateway
   and a DNS server, instead of building them into the kernel. Fills in
   `net` and returns true, or leaves it alone and returns false. Prints
   what it got. Waits, so call it from a thread, not a net thread. */
bool dhcp_configure(void);

/* Ask the server that gave us the address to let us keep it. It goes on
   working meanwhile. False if there is no lease, or no answer. */
bool dhcp_renew(void);

/* Use this address (made by hand, `fixed`) instead of asking for one. */
void dhcp_use_fixed(const struct net_config *config);

/* Start the thread that renews the lease in time (item 59): from half of
   it on with the server that gave it, from 7/8 on with any server, and
   when it has run out it asks for a new address. Without an address at all
   it goes on trying. */
void dhcp_init(void);

/* Seconds until the lease runs out, 0 if there is none. */
uint32_t dhcp_seconds_left(void);
