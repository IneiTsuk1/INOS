#pragma once
#include <stdbool.h>

/* DHCP (step 48): ask the network for an address, a netmask, a gateway
   and a DNS server, instead of building them into the kernel. Fills in
   `net` and returns true, or leaves it alone and returns false. Prints
   what it got. Waits, so call it from a thread, not the net thread. */
bool dhcp_configure(void);
