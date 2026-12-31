#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "packet.h"

/* The loopback interface: packets that this machine sends to itself, at
   127.0.0.1, ::1 or its own address. They go on a queue, and a thread of
   its own hands them back to ip_receive, as if a card had. */

void loopback_init(void);

/* Take over an IP packet for this machine. Never waits. */
bool loopback_send(struct packet *p, uint16_t type);

/* Pretend to be a bad line, to test TCP: lose so many of every 100 packets,
   and let so many overtake those before them. 0 and 0 is normal. */
void loopback_set_faults(uint32_t lose, uint32_t reorder);
void loopback_counts(uint64_t *packets, uint64_t *dropped, uint64_t *reordered);
