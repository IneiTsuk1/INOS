#pragma once
#include <stdbool.h>
#include "net.h"
#include "packet.h"

/* The machines on our own network and their MAC addresses. ARP (net.c)
   finds them for IPv4, neighbour discovery (ipv6.c) for IPv6; both keep
   what they learn here. */

/* Send an IP packet to `hop`, a machine on our network. If its MAC
   address is not known yet, ask for it and keep the packet for the
   answer. Never waits. */
bool neighbour_send(struct net_addr hop, uint16_t type, struct packet *p);

/* `address` is at `mac`: send what waited for it. Unless `add`, only if
   someone wanted to know. */
void neighbour_learned(struct net_addr address, const uint8_t mac[6], bool add);

/* Find `address`, asking and waiting up to `ms` milliseconds. */
bool neighbour_resolve(struct net_addr address, uint8_t mac[6], uint64_t ms);

/* Forget what we know about it (arp -d), or about everyone. */
void neighbour_forget(struct net_addr address);
void neighbour_forget_all(void);

/* Ask again where no answer came, and give up after a few times. From the
   network's timer thread. */
void neighbour_tick(void);

/* Print them, a line each: ADDRESS MAC STATE SECONDS. */
void neighbour_list(void);
