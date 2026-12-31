#pragma once
#include <stdbool.h>
#include "net.h"

/* DNS (step 48): turn a name such as github.com into an address, by asking
   the DNS server that DHCP, or an IPv6 router, told us about. An IPv4
   address if there is one, else an IPv6 one. Waits up to 2 seconds per try,
   so call it from a thread, not the net thread. False if there is no such
   name, no address for it, or no answer. */
bool dns_lookup(const char *name, struct net_addr *out);

/* What the last failed lookup ran into, for messages. */
const char *dns_error(void);

/* Write the DNS server's address to /etc/resolv.conf, where user programs
   look for it, as on Unix (step 51). False if there is no server or the
   file could not be written. */
bool dns_save_config(void);
